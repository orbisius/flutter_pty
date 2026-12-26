#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <Windows.h>

#include "flutter_pty.h"

#include "include/dart_api.h"
#include "include/dart_api_dl.h"
#include "include/dart_native_api.h"

// WRITING NEVER HAPPENS ON THE CALLER'S THREAD.
//
// `WriteFile` on a pipe blocks once the pipe is full and the child is not
// reading, and the caller here is Dart's UI thread — so a paste into a program
// that has stopped consuming stdin froze the whole app. Worse, the previous code
// followed every write with `FlushFileBuffers`, which waits for the READER to
// consume, so it blocked even when the pipe had room.
//
// The Unix side hit the same wall and is fixed the same way, so the two
// platforms behave alike: `pty_write` copies the bytes and returns, and one
// thread per pty drains the queue. A large paste — a 7 MB file into
// `cat > out.txt` — streams out while the terminal stays responsive.
typedef struct PtyWriteChunk
{
    char *bytes;

    size_t length;

    struct PtyWriteChunk *next;

} PtyWriteChunk;

// A runaway guard, NOT a paste limit: normal pastes are megabytes and must all
// arrive, so this sits far above them and only catches a child that has stopped
// reading forever.
#define PTY_WRITE_QUEUE_MAX_BYTES (256 * 1024 * 1024)

typedef struct PtyWriteQueue
{
    CRITICAL_SECTION lock;

    CONDITION_VARIABLE pending;

    PtyWriteChunk *head;

    PtyWriteChunk *tail;

    size_t queuedBytes;

    HANDLE fileHandle;

    // False when the queue could not be set up; `pty_write` then writes inline
    // rather than losing the data.
    BOOL running;

    // Set once the pty is finished, so the writer thread stops waiting for work
    // instead of parking forever — one leaked thread per pty otherwise.
    BOOL closed;

} PtyWriteQueue;

// Defined here, above the read loop, because that loop takes the HANDLE and
// reads its fields — a forward declaration would not be enough.
typedef struct PtyHandle
{
    HANDLE inputWriteSide;

    HANDLE outputReadSide;

    // NULL once the console is closed. Read and changed under [consoleLock], so a
    // resize never reaches a console that is gone.
    HPCON hPty;

    CRITICAL_SECTION consoleLock;

    DWORD dwProcessId;

    BOOL ackRead;

    // Never closed: Dart may acknowledge a read at any time, even after the exit.
    HANDLE hMutex;

    // Set once acknowledgements stop coming, because the child exited or a read
    // could not be posted to Dart: the reader then stops waiting on [hMutex].
    volatile LONG isReadUnlimited;

    PtyWriteQueue write_queue;

} PtyHandle;

// The read loop closes the queue when the pty ends, so it needs this before the
// definition further down.
static void pty_write_queue_close(PtyWriteQueue *queue);

// The UTF-8 text Dart passes, as the UTF-16 Windows takes: a byte-by-byte copy
// garbles every character outside ASCII, a user's home folder included. [byteCount]
// counts the terminating NULs to convert, or is -1 for one string. NULL when the
// text can't be converted.
static LPWSTR convert_to_wide(const char *text, int byteCount)
{
    int wideCount = MultiByteToWideChar(CP_UTF8, 0, text, byteCount, NULL, 0);

    if (wideCount <= 0)
    {
        return NULL;
    }

    LPWSTR wideText = malloc((size_t)wideCount * sizeof(WCHAR));

    if (wideText == NULL)
    {
        return NULL;
    }

    if (MultiByteToWideChar(CP_UTF8, 0, text, byteCount, wideText, wideCount) <= 0)
    {
        free(wideText);

        return NULL;
    }

    return wideText;
}

// The command line: [arguments] joined by spaces. It already starts with the
// program, as an argv does, so [executable] is used only when it is empty; adding
// it in front named the program twice, and PowerShell then ran a PowerShell inside
// itself. The program is quoted when its path has a space, or Windows would try
// `C:\Program.exe` for `C:\Program Files\...` first. The other arguments arrive
// quoted by the caller.
static LPWSTR build_command(char *executable, char **arguments)
{
    char *program = executable;

    if (arguments != NULL && arguments[0] != NULL)
    {
        program = arguments[0];
    }

    if (program == NULL)
    {
        return NULL;
    }

    size_t programLength = strlen(program);
    BOOL isQuoted = programLength > 0 && program[0] == '"';
    BOOL needsQuotes = !isQuoted && strpbrk(program, " \t") != NULL;

    // The quotes and the NUL.
    size_t byteCount = programLength + 3;

    for (int i = 1; arguments != NULL && arguments[0] != NULL && arguments[i] != NULL; i++)
    {
        byteCount += strlen(arguments[i]) + 1;
    }

    char *command = malloc(byteCount);

    if (command == NULL)
    {
        return NULL;
    }

    size_t offset = 0;

    if (needsQuotes)
    {
        command[offset++] = '"';
    }

    memcpy(command + offset, program, programLength);
    offset += programLength;

    if (needsQuotes)
    {
        command[offset++] = '"';
    }

    for (int i = 1; arguments != NULL && arguments[0] != NULL && arguments[i] != NULL; i++)
    {
        size_t argumentLength = strlen(arguments[i]);

        command[offset++] = ' ';
        memcpy(command + offset, arguments[i], argumentLength);
        offset += argumentLength;
    }

    command[offset] = '\0';

    LPWSTR wideCommand = convert_to_wide(command, -1);

    free(command);

    return wideCommand;
}

// The environment block: each `NAME=value` ends in a NUL, and one more NUL ends the
// block. Converted as one piece, separators included. NULL for no environment, so
// the child inherits the app's.
static LPWSTR build_environment(char **environment)
{
    if (environment == NULL)
    {
        return NULL;
    }

    // The NUL that ends the block, plus the one an empty block needs before it.
    size_t byteCount = 2;

    for (int i = 0; environment[i] != NULL; i++)
    {
        byteCount += strlen(environment[i]) + 1;
    }

    char *block = malloc(byteCount);

    if (block == NULL)
    {
        return NULL;
    }

    size_t offset = 0;

    for (int i = 0; environment[i] != NULL; i++)
    {
        size_t entryLength = strlen(environment[i]);

        memcpy(block + offset, environment[i], entryLength);
        offset += entryLength;
        block[offset++] = '\0';
    }

    // An empty block is two NULs; a full one gets its last NUL here.
    if (offset == 0)
    {
        block[offset++] = '\0';
    }

    block[offset++] = '\0';

    LPWSTR wideBlock = convert_to_wide(block, (int)offset);

    free(block);

    return wideBlock;
}

// NULL for no folder, so the child starts where the app is.
static LPWSTR build_working_directory(char *working_directory)
{
    if (working_directory == NULL || working_directory[0] == '\0')
    {
        return NULL;
    }

    LPWSTR wideDirectory = convert_to_wide(working_directory, -1);

    return wideDirectory;
}

// The HANDLE, not a copy of its fields: the loop needs the pipe, the read
// semaphore, the ack flag and the write queue, and listing them one by one meant
// every new need changed this struct, the thread starter and the call site
// together.
//
// [port] stays separate because it is the one thing that does NOT live on the
// handle — it belongs to the create options.
typedef struct ReadLoopOptions
{
    PtyHandle *handle;

    Dart_Port port;

} ReadLoopOptions;

// See the note in flutter_pty_unix.c — one read is one Dart port message, so the
// read size is what decides throughput under heavy output.
#define PTY_READ_BUFFER_SIZE (64 * 1024)

// How many reads may be outstanding before the reader waits for the app to
// acknowledge one. A single permit lets no reading happen while the app parses,
// which costs most of the throughput; a few permits bound the read-ahead without
// giving that up. The bound is the point — it is what keeps a flood from queueing
// thousands of messages ahead of the user's next keystroke.
#define PTY_READ_CREDITS 4

// Lets the reader read on without acknowledgements, and wakes it if it is waiting
// for one: nobody will send another.
static void make_reads_unlimited(PtyHandle *handle)
{
    InterlockedExchange(&handle->isReadUnlimited, 1);

    // Fails when every credit is already free, and then nobody is waiting.
    ReleaseSemaphore(handle->hMutex, 1, NULL);
}

static DWORD WINAPI read_loop(LPVOID arg)
{
    ReadLoopOptions *options = (ReadLoopOptions *)arg;

    char buffer[PTY_READ_BUFFER_SIZE];

    while (1)
    {
        DWORD readlen = 0;

        if (options->handle->ackRead && !options->handle->isReadUnlimited)
        {
            WaitForSingleObject(options->handle->hMutex, INFINITE);
        }

        BOOL ok = ReadFile(options->handle->outputReadSide, buffer, sizeof(buffer), &readlen, NULL);

        // Broken once the console is closed and its last output read.
        if (!ok || readlen == 0)
        {
            break;
        }

        Dart_CObject result;
        result.type = Dart_CObject_kTypedData;
        result.value.as_typed_data.type = Dart_TypedData_kUint8;
        result.value.as_typed_data.length = readlen;
        result.value.as_typed_data.values = (uint8_t *)buffer;

        BOOL isPosted = Dart_PostCObject_DL(options->port, &result);

        // The app has stopped listening, so no acknowledgement will come again.
        if (!isPosted && options->handle->ackRead)
        {
            make_reads_unlimited(options->handle);
        }
    }

    CloseHandle(options->handle->outputReadSide);

    pty_write_queue_close(&options->handle->write_queue);

    free(options);

    return 0;
}

static void start_read_thread(PtyHandle *handle, Dart_Port port)
{
    ReadLoopOptions *options = malloc(sizeof(ReadLoopOptions));

    options->handle = handle;
    options->port = port;

    DWORD thread_id;

    HANDLE thread = CreateThread(NULL, 0, read_loop, options, 0, &thread_id);

    if (thread == NULL)
    {
        free(options);

        return;
    }

    // Nothing waits for the thread, and an open handle keeps it after it ends.
    CloseHandle(thread);
}

// Closes the console once, and makes [pty_resize] find it gone. Closing it ends
// the console host and, once its last output is read, the output pipe.
static void close_console(PtyHandle *handle)
{
    EnterCriticalSection(&handle->consoleLock);

    HPCON hPty = handle->hPty;

    handle->hPty = NULL;

    LeaveCriticalSection(&handle->consoleLock);

    // Outside the lock: on older Windows 10 builds this waits until the console's
    // last output has been read, and a resize must not wait for that.
    if (hPty != NULL)
    {
        ClosePseudoConsole(hPty);
    }
}

// What the exit watcher releases once the process has exited.
typedef struct WaitExitOptions
{
    PtyHandle *handle;

    HANDLE hProcess;

    HANDLE hThread;

    LPPROC_THREAD_ATTRIBUTE_LIST attributeList;

    Dart_Port port;

} WaitExitOptions;

static DWORD WINAPI wait_exit_thread(LPVOID arg)
{
    WaitExitOptions *options = (WaitExitOptions *)arg;

    DWORD exit_code = 0;

    WaitForSingleObject(options->hProcess, INFINITE);

    GetExitCodeProcess(options->hProcess, &exit_code);

    // Before the console is closed: it finishes only once its last output has been
    // read, and Dart stops acknowledging reads once it hears of the exit.
    if (options->handle->ackRead)
    {
        make_reads_unlimited(options->handle);
    }

    Dart_PostInteger_DL(options->port, exit_code);

    close_console(options->handle);

    CloseHandle(options->hThread);
    CloseHandle(options->hProcess);

    DeleteProcThreadAttributeList(options->attributeList);
    free(options->attributeList);

    free(options);

    return 0;
}

static void start_wait_exit_thread(PtyHandle *handle, PROCESS_INFORMATION *processInfo, LPPROC_THREAD_ATTRIBUTE_LIST attributeList, Dart_Port port)
{
    WaitExitOptions *options = malloc(sizeof(WaitExitOptions));

    if (options == NULL)
    {
        return;
    }

    options->handle = handle;
    options->hProcess = processInfo->hProcess;
    options->hThread = processInfo->hThread;
    options->attributeList = attributeList;
    options->port = port;

    DWORD thread_id;

    HANDLE thread = CreateThread(NULL, 0, wait_exit_thread, options, 0, &thread_id);

    if (thread == NULL)
    {
        free(options);

        return;
    }

    // Nothing waits for the thread, and an open handle keeps it after it ends.
    CloseHandle(thread);
}

// Writes every byte or reports how far it got.
//
// `WriteFile` on a pipe may report fewer bytes than asked for, so the single
// unchecked call this replaces could drop the tail of a large paste.
static size_t write_all(HANDLE fileHandle, const char *bytes, size_t length)
{
    size_t written = 0;

    while (written < length)
    {
        DWORD chunkWritten = 0;

        // DWORD is 32-bit while the queue counts in size_t, so a single write is
        // capped rather than truncated by the conversion.
        size_t remaining = length - written;
        DWORD toWrite = remaining > MAXDWORD ? MAXDWORD : (DWORD)remaining;

        if (!WriteFile(fileHandle, bytes + written, toWrite, &chunkWritten, NULL))
        {
            break;
        }

        if (chunkWritten == 0)
        {
            break;
        }

        written += chunkWritten;
    }

    return written;
}

static DWORD WINAPI write_loop(LPVOID arg)
{
    PtyWriteQueue *queue = (PtyWriteQueue *)arg;

    while (1)
    {
        EnterCriticalSection(&queue->lock);

        while (queue->head == NULL && !queue->closed)
        {
            SleepConditionVariableCS(&queue->pending, &queue->lock, INFINITE);
        }

        // Drain first, THEN exit: bytes already accepted from the caller are
        // still owed to the child.
        if (queue->head == NULL)
        {
            // The reader has seen the end and nothing is left to write, so this
            // thread is the last to use the pipe; `pty_write` sees [closed] under
            // this lock and writes no more.
            CloseHandle(queue->fileHandle);

            queue->fileHandle = NULL;

            LeaveCriticalSection(&queue->lock);

            break;
        }

        PtyWriteChunk *chunk = queue->head;

        queue->head = chunk->next;

        if (queue->head == NULL)
        {
            queue->tail = NULL;
        }

        queue->queuedBytes -= chunk->length;

        // The blocking write happens OUTSIDE the lock, so a stalled child cannot
        // stop `pty_write` from queueing the next chunk.
        LeaveCriticalSection(&queue->lock);

        write_all(queue->fileHandle, chunk->bytes, chunk->length);

        free(chunk->bytes);
        free(chunk);
    }

    return 0;
}

// Returns TRUE on success. The CALLER MUST check it: a queue that silently
// failed to start would send every keystroke down a path that does nothing.
static BOOL pty_write_queue_init(PtyWriteQueue *queue, HANDLE fileHandle)
{
    queue->head = NULL;
    queue->tail = NULL;
    queue->queuedBytes = 0;
    queue->fileHandle = fileHandle;
    queue->running = FALSE;
    queue->closed = FALSE;

    InitializeCriticalSection(&queue->lock);
    InitializeConditionVariable(&queue->pending);

    DWORD threadId = 0;

    HANDLE thread = CreateThread(NULL, 0, write_loop, queue, 0, &threadId);

    if (thread == NULL)
    {
        DeleteCriticalSection(&queue->lock);

        return FALSE;
    }

    CloseHandle(thread);

    queue->running = TRUE;

    return TRUE;
}

// Tells the writer thread the pty is finished, so it drains what it still holds
// and then exits.
static void pty_write_queue_close(PtyWriteQueue *queue)
{
    if (!queue->running)
    {
        return;
    }

    EnterCriticalSection(&queue->lock);

    queue->closed = TRUE;

    WakeConditionVariable(&queue->pending);

    LeaveCriticalSection(&queue->lock);
}

char *error_message = NULL;

FFI_PLUGIN_EXPORT PtyHandle *pty_create(PtyOptions *options)
{
    HANDLE inputReadSide = NULL;
    HANDLE inputWriteSide = NULL;

    HANDLE outputReadSide = NULL;
    HANDLE outputWriteSide = NULL;

    if (!CreatePipe(&inputReadSide, &inputWriteSide, NULL, 0))
    {
        error_message = "Failed to create input pipe";
        return NULL;
    }

    if (!CreatePipe(&outputReadSide, &outputWriteSide, NULL, 0))
    {
        CloseHandle(inputReadSide);
        CloseHandle(inputWriteSide);

        error_message = "Failed to create output pipe";
        return NULL;
    }

    COORD size;

    size.X = options->cols;
    size.Y = options->rows;

    HPCON hPty;

    HRESULT result = CreatePseudoConsole(size, inputReadSide, outputWriteSide, 0, &hPty);

    // The console holds its own copies of its ends of the pipes. Kept open here,
    // they would keep the output pipe from ever ending, so the reader would never
    // learn that the pane is gone.
    CloseHandle(inputReadSide);
    CloseHandle(outputWriteSide);

    if (FAILED(result))
    {
        CloseHandle(inputWriteSide);
        CloseHandle(outputReadSide);

        error_message = "Failed to create pseudo console";
        return NULL;
    }

    STARTUPINFOEXW startupInfo;

    ZeroMemory(&startupInfo, sizeof(startupInfo));
    startupInfo.StartupInfo.cb = sizeof(startupInfo);

    startupInfo.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startupInfo.StartupInfo.hStdInput = NULL;
    startupInfo.StartupInfo.hStdOutput = NULL;
    startupInfo.StartupInfo.hStdError = NULL;

    SIZE_T bytesRequired = 0;
    InitializeProcThreadAttributeList(NULL, 1, 0, &bytesRequired);
    startupInfo.lpAttributeList = (LPPROC_THREAD_ATTRIBUTE_LIST)malloc(bytesRequired);

    BOOL ok = startupInfo.lpAttributeList != NULL &&
              InitializeProcThreadAttributeList(startupInfo.lpAttributeList, 1, 0, &bytesRequired);

    if (!ok)
    {
        free(startupInfo.lpAttributeList);
        ClosePseudoConsole(hPty);
        CloseHandle(inputWriteSide);
        CloseHandle(outputReadSide);

        error_message = "Failed to initialize proc thread attribute list";
        return NULL;
    }

    ok = UpdateProcThreadAttribute(startupInfo.lpAttributeList,
                                   0,
                                   PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE,
                                   hPty,
                                   sizeof(hPty),
                                   NULL,
                                   NULL);

    LPWSTR command = NULL;
    LPWSTR environment_block = NULL;
    LPWSTR working_directory = NULL;

    if (ok)
    {
        command = build_command(options->executable, options->arguments);
        environment_block = build_environment(options->environment);
        working_directory = build_working_directory(options->working_directory);
    }

    // A text that could not be converted fails the pane: started without it, the
    // child would inherit the app's environment, or the app's folder.
    BOOL isEnvironmentReady = options->environment == NULL || environment_block != NULL;
    BOOL isDirectoryReady = options->working_directory == NULL || options->working_directory[0] == '\0' || working_directory != NULL;

    PROCESS_INFORMATION processInfo;
    ZeroMemory(&processInfo, sizeof(processInfo));

    ok = ok && command != NULL && isEnvironmentReady && isDirectoryReady &&
         CreateProcessW(NULL,
                        command,
                        NULL,
                        NULL,
                        FALSE,
                        EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT,
                        environment_block,
                        working_directory,
                        &startupInfo.StartupInfo,
                        &processInfo);

    DWORD createError = GetLastError();

    free(command);
    free(environment_block);
    free(working_directory);

    if (!ok)
    {
        DeleteProcThreadAttributeList(startupInfo.lpAttributeList);
        free(startupInfo.lpAttributeList);
        ClosePseudoConsole(hPty);
        CloseHandle(inputWriteSide);
        CloseHandle(outputReadSide);

        error_message = "Failed to create process";
        fprintf(stderr, "flutter_pty: the process could not be started (%lu)\n", createError);
        return NULL;
    }

    HANDLE mutex = CreateSemaphore(
        NULL,               // default security attributes
        PTY_READ_CREDITS,   // initial count
        PTY_READ_CREDITS,   // maximum count
        NULL);

    // The handle is built BEFORE the threads start, because the read loop now
    // takes it — and because the write queue must exist before anything can be
    // written to the pty.
    PtyHandle *pty = malloc(sizeof(PtyHandle));

    if (pty == NULL)
    {
        // Closing the console ends the process that was just started in it.
        DeleteProcThreadAttributeList(startupInfo.lpAttributeList);
        free(startupInfo.lpAttributeList);
        ClosePseudoConsole(hPty);
        CloseHandle(inputWriteSide);
        CloseHandle(outputReadSide);
        CloseHandle(processInfo.hThread);
        CloseHandle(processInfo.hProcess);

        error_message = "Failed to allocate pty handle";
        return NULL;
    }

    pty->inputWriteSide = inputWriteSide;
    pty->outputReadSide = outputReadSide;
    pty->hPty = hPty;
    pty->dwProcessId = processInfo.dwProcessId;
    pty->hMutex = mutex;
    pty->isReadUnlimited = 0;

    InitializeCriticalSection(&pty->consoleLock);

    // Reading UNBOUNDED beats not reading at all: without the semaphore the
    // terminal keeps working, it only loses the flood bound.
    pty->ackRead = options->ackRead && mutex != NULL;

    if (!pty_write_queue_init(&pty->write_queue, inputWriteSide))
    {
        // Inline writes are what this replaced, so the terminal still works — it
        // just regains the old risk of blocking the caller. Said out loud rather
        // than swallowed.
        fprintf(stderr, "flutter_pty: write queue unavailable (%lu), writing inline\n", GetLastError());
    }

    start_read_thread(pty, options->stdout_port);

    start_wait_exit_thread(pty, &processInfo, startupInfo.lpAttributeList, options->exit_port);

    return pty;
}

// `bypassLineDiscipline` is read and ignored: a Windows pty is a PIPE with no
// line discipline, so there is no canonical mode to step around and no per-line
// limit to hit. The field exists so both platforms present one signature.
FFI_PLUGIN_EXPORT void pty_write(PtyHandle *handle, PtyWriteOptions *options)
{
    if (options == NULL)
    {
        return;
    }

    char *buffer = options->buffer;
    const int length = options->length;

    if (buffer == NULL || length <= 0)
    {
        return;
    }

    // No queue means the setup failed and said so at create time. Writing inline
    // keeps the terminal usable — it can block the caller, which is the old
    // behavior, and that beats dropping what the user typed.
    if (!handle->write_queue.running)
    {
        write_all(handle->inputWriteSide, buffer, (size_t)length);

        return;
    }

    // Before the copy, and needing no lock: a write larger than the whole queue can
    // never be queued, so copying it would only be thrown away.
    if ((size_t)length > PTY_WRITE_QUEUE_MAX_BYTES)
    {
        fprintf(stderr, "flutter_pty: a write of %d bytes is larger than the write queue, dropped\n", length);

        return;
    }

    // COPIED because the caller frees its buffer as soon as this returns, while
    // the writer thread reads it later.
    char *bytes = (char *)malloc((size_t)length);

    if (bytes == NULL)
    {
        fprintf(stderr, "flutter_pty: out of memory queueing %d bytes to write\n", length);

        return;
    }

    memcpy(bytes, buffer, (size_t)length);

    PtyWriteChunk *chunk = (PtyWriteChunk *)malloc(sizeof(PtyWriteChunk));

    if (chunk == NULL)
    {
        free(bytes);

        fprintf(stderr, "flutter_pty: out of memory queueing a write of %d bytes\n", length);

        return;
    }

    chunk->bytes = bytes;
    chunk->length = (size_t)length;
    chunk->next = NULL;

    EnterCriticalSection(&handle->write_queue.lock);

    // The child is gone, so there is nobody left to read this.
    if (handle->write_queue.closed)
    {
        LeaveCriticalSection(&handle->write_queue.lock);

        free(chunk->bytes);
        free(chunk);

        return;
    }

    if (handle->write_queue.queuedBytes + (size_t)length > PTY_WRITE_QUEUE_MAX_BYTES)
    {
        LeaveCriticalSection(&handle->write_queue.lock);

        free(chunk->bytes);
        free(chunk);

        fprintf(stderr, "flutter_pty: write queue full (%zu bytes unread by the child), dropped %d bytes\n",
                handle->write_queue.queuedBytes, length);

        return;
    }

    if (handle->write_queue.tail == NULL)
    {
        handle->write_queue.head = chunk;
        handle->write_queue.tail = chunk;
    }
    else
    {
        handle->write_queue.tail->next = chunk;
        handle->write_queue.tail = chunk;
    }

    handle->write_queue.queuedBytes += (size_t)length;

    WakeConditionVariable(&handle->write_queue.pending);

    LeaveCriticalSection(&handle->write_queue.lock);
}

FFI_PLUGIN_EXPORT void pty_ack_read(PtyHandle *handle)
{
    if (handle->ackRead)
    {
        ReleaseSemaphore(handle->hMutex, 1, NULL);
    }
}

FFI_PLUGIN_EXPORT int pty_resize(PtyHandle *handle, int rows, int cols)
{
    COORD size;

    size.X = cols;
    size.Y = rows;

    // The exit watcher closes the console under this lock, and leaves NULL.
    EnterCriticalSection(&handle->consoleLock);

    int result = -1;

    if (handle->hPty != NULL)
    {
        result = ResizePseudoConsole(handle->hPty, size);
    }

    LeaveCriticalSection(&handle->consoleLock);

    return result;
}

FFI_PLUGIN_EXPORT int pty_getpid(PtyHandle *handle)
{
    return (int)handle->dwProcessId;
}

FFI_PLUGIN_EXPORT char *pty_error()
{
    return error_message;
}
