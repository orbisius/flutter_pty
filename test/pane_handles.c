// Proves a pane gives back everything it took once it ends, and keeps its terminal to itself.
//
// Before: every pane left two files open in the app until it quit, so a window used
// for days ran out of them; every later shell inherited the earlier panes' terminals,
// so a program in one pane could read what was typed in another; a reader whose
// reads went unacknowledged when its pane ended never let go; and a program that
// could not be started left a second copy of the app running behind the pane.
//
// Build and run from the repo root:
//
//   cc -I src -I src/include -o /tmp/pty_pane_handles test/pane_handles.c src/flutter_pty.c && /tmp/pty_pane_handles
//
// Exits non-zero and says which expectation failed, so it is usable as a gate.

#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifdef __APPLE__
#include <mach/mach.h>
#else
#include <dirent.h>
#include <sys/syscall.h>
#endif

#include "flutter_pty.h"
#include "dart_api_dl.h"

// Enough panes that a leak of one file each shows far above any noise.
#define TEST_PANE_COUNT 40

// Far more than a pty holds at once, so the end of it is still on its way when
// the child exits.
#define TEST_OUTPUT_BYTES 300000

#define TEST_MISSING_PROGRAM "/nonexistent/pty_pane_handles_program"

// What a shell reports for a command it could not run.
#define TEST_NOT_RUN_EXIT_CODE 127

// Rounds of one signal to each of the pane's threads, so the reader and the exit
// watcher are each hit while they wait.
#define TEST_SIGNAL_ROUNDS 50

#define TEST_ESCAPED_MARKER_FILE "/tmp/pty_pane_handles_escaped"

// No Dart here. Reads are counted and the exit code kept, so the checks can see
// what a pane delivered; a post fails, as it does for a port the app closed,
// while `isAppListening` is false.
static long long receivedByteCount = 0;

static long long lastExitCode = -1;

static bool isAppListening = true;

static bool record_exit_code(Dart_Port_DL port, int64_t message)
{
    __atomic_store_n(&lastExitCode, message, __ATOMIC_SEQ_CST);

    return true;
}

static bool count_output(Dart_Port_DL port, Dart_CObject *message)
{
    if (!__atomic_load_n(&isAppListening, __ATOMIC_SEQ_CST))
    {
        return false;
    }

    if (message->type == Dart_CObject_kTypedData)
    {
        __atomic_fetch_add(&receivedByteCount, message->value.as_typed_data.length, __ATOMIC_SEQ_CST);
    }

    return true;
}

// Installed without SA_RESTART, so a wait it interrupts returns EINTR.
static void ignore_signal(int signalNumber)
{
}

// Thread by thread, because a signal sent to the process lands on whichever thread
// the kernel picks, often the same one every time.
static void signal_other_threads(int signalNumber)
{
#ifdef __APPLE__
    thread_act_array_t threads;
    mach_msg_type_number_t threadCount;

    if (task_threads(mach_task_self(), &threads, &threadCount) != KERN_SUCCESS)
    {
        return;
    }

    for (mach_msg_type_number_t i = 0; i < threadCount; i++)
    {
        pthread_t thread = pthread_from_mach_thread_np(threads[i]);

        if (thread != NULL && !pthread_equal(thread, pthread_self()))
        {
            pthread_kill(thread, signalNumber);
        }

        mach_port_deallocate(mach_task_self(), threads[i]);
    }

    vm_deallocate(mach_task_self(), (vm_address_t)threads, threadCount * sizeof(thread_act_t));
#else
    DIR *taskDir = opendir("/proc/self/task");
    long ownThreadId = syscall(SYS_gettid);
    struct dirent *entry;

    while (taskDir != NULL && (entry = readdir(taskDir)) != NULL)
    {
        long threadId = atol(entry->d_name);

        if (threadId > 0 && threadId != ownThreadId)
        {
            syscall(SYS_tgkill, getpid(), threadId, signalNumber);
        }
    }

    if (taskDir != NULL)
    {
        closedir(taskDir);
    }
#endif
}

static int count_open_files(void)
{
    int count = 0;

    for (int fd = 0; fd < 4096; fd++)
    {
        if (fcntl(fd, F_GETFD) != -1)
        {
            count++;
        }
    }

    return count;
}

// The library's own thread reaps the child; this waits until it has.
static void wait_until_gone(int pid)
{
    for (int i = 0; i < 500 && kill(pid, 0) == 0; i++)
    {
        usleep(10 * 1000);
    }
}

// The reader and writer threads finish on their own once the child is gone.
static void wait_until_open_files(int expectedCount)
{
    for (int i = 0; i < 300 && count_open_files() != expectedCount; i++)
    {
        usleep(10 * 1000);
    }
}

// A pane running `script` in `executable`. `stty -echo raw` in a script keeps the
// terminal from echoing or changing what the script prints.
static PtyHandle *open_pane(char *executable, char *script, bool ackRead)
{
    char *arguments[] = {executable, "-c", script, NULL};

    PtyOptions options;

    memset(&options, 0, sizeof(options));

    options.rows = 24;
    options.cols = 80;
    options.executable = executable;
    options.arguments = arguments;
    options.ackRead = ackRead;

    pid_t testPid = getpid();

    PtyHandle *handle = pty_create(&options);

    // Only a child that failed to start its program and went on anyway gets here.
    if (getpid() != testPid)
    {
        int markerFd = open(TEST_ESCAPED_MARKER_FILE, O_CREAT | O_WRONLY, 0600);

        close(markerFd);
        _exit(0);
    }

    if (handle == NULL)
    {
        fprintf(stderr, "FAIL: pty_create returned NULL\n");
        exit(2);
    }

    return handle;
}

int main(void)
{
    Dart_PostInteger_DL = record_exit_code;
    Dart_PostCObject_DL = count_output;

    int failures = 0;

    int filesBefore = count_open_files();

    PtyHandle *lastEnded = NULL;

    for (int i = 0; i < TEST_PANE_COUNT; i++)
    {
        lastEnded = open_pane("sh", "stty -echo raw; exit 0", false);

        wait_until_gone(pty_getpid(lastEnded));
    }

    wait_until_open_files(filesBefore);

    int filesAfter = count_open_files();

    printf("open files before %d ended panes: %d, after: %d\n", TEST_PANE_COUNT, filesBefore, filesAfter);

    if (filesAfter != filesBefore)
    {
        printf("FAIL: ended panes leave %d files open\n", filesAfter - filesBefore);
        failures++;
    }

    // Its pty is closed by now; a late resize must fail rather than reach a file
    // that got the same number since.
    int resizeResult = pty_resize(lastEnded, 30, 100);

    printf("resize of an ended pane: %d\n", resizeResult);

    if (resizeResult != -1)
    {
        printf("FAIL: an ended pane still resized something\n");
        failures++;
    }

    // Everything a pane printed arrives, the end included, although the child is
    // gone by the time the reader gets to it.
    char outputScript[128];

    snprintf(outputScript, sizeof(outputScript), "stty -echo raw; head -c %d /dev/zero; exit 0", TEST_OUTPUT_BYTES);

    __atomic_store_n(&receivedByteCount, 0, __ATOMIC_SEQ_CST);

    PtyHandle *printingPane = open_pane("sh", outputScript, false);

    wait_until_gone(pty_getpid(printingPane));
    wait_until_open_files(filesBefore);

    long long receivedBytes = __atomic_load_n(&receivedByteCount, __ATOMIC_SEQ_CST);
    int filesAfterPrinting = count_open_files();

    printf("bytes printed: %d, arrived: %lld, open files after: %d\n", TEST_OUTPUT_BYTES, receivedBytes, filesAfterPrinting);

    if (receivedBytes != TEST_OUTPUT_BYTES)
    {
        printf("FAIL: the end of a pane's output was lost\n");
        failures++;
    }

    if (filesAfterPrinting != filesBefore)
    {
        printf("FAIL: a pane that printed to the end kept its files open\n");
        failures++;
    }

    // The app has stopped listening and will acknowledge nothing more, while the
    // program goes on printing as it ends: more separate reads than there are
    // credits, then more than one read holds. The program must still be able to
    // exit, and the pane let go.
    __atomic_store_n(&isAppListening, false, __ATOMIC_SEQ_CST);

    PtyHandle *abandonedPane = open_pane("sh", "stty -echo raw; for i in 1 2 3 4 5 6; do printf x; sleep 0.1; done; head -c 2000 /dev/zero; exit 0", true);

    wait_until_gone(pty_getpid(abandonedPane));
    wait_until_open_files(filesBefore);

    __atomic_store_n(&isAppListening, true, __ATOMIC_SEQ_CST);

    bool isAbandonedChildGone = kill(pty_getpid(abandonedPane), 0) != 0;
    int filesAfterAbandoned = count_open_files();

    printf("pane the app stopped listening to: child gone: %s, open files after: %d\n", isAbandonedChildGone ? "yes" : "no", filesAfterAbandoned);

    if (!isAbandonedChildGone || filesAfterAbandoned != filesBefore)
    {
        printf("FAIL: a pane the app stopped listening to could not end, or kept its files open\n");
        failures++;
    }

    // The app listens until the exit, and the reads still in flight then are never
    // acknowledged. Here every credit is spent on the program's own output, so the
    // read that finds the end has none left.
    PtyHandle *inFlightPane = open_pane("sh", "stty -echo raw; for i in 1 2 3 4 5 6 7 8; do printf x; sleep 0.2; done; exit 0", true);

    for (int i = 0; i < 4; i++)
    {
        pty_ack_read(inFlightPane);
    }

    wait_until_gone(pty_getpid(inFlightPane));
    wait_until_open_files(filesBefore);

    int filesAfterInFlight = count_open_files();

    printf("open files after a pane that ended with every credit spent: %d\n", filesAfterInFlight);

    if (filesAfterInFlight != filesBefore)
    {
        printf("FAIL: reads in flight when a pane ended kept its files open\n");
        failures++;
    }

    // A program that cannot be started ends its child with 127, rather than the
    // child carrying on as a copy of the caller.
    unlink(TEST_ESCAPED_MARKER_FILE);
    __atomic_store_n(&lastExitCode, -1, __ATOMIC_SEQ_CST);

    PtyHandle *missingProgramPane = open_pane(TEST_MISSING_PROGRAM, "", false);

    wait_until_gone(pty_getpid(missingProgramPane));
    wait_until_open_files(filesBefore);

    for (int i = 0; i < 100 && __atomic_load_n(&lastExitCode, __ATOMIC_SEQ_CST) == -1; i++)
    {
        usleep(10 * 1000);
    }

    bool isEscaped = access(TEST_ESCAPED_MARKER_FILE, F_OK) == 0;
    long long missingProgramExitCode = __atomic_load_n(&lastExitCode, __ATOMIC_SEQ_CST);

    printf("missing program: exit code %lld, child ran on: %s\n", missingProgramExitCode, isEscaped ? "yes" : "no");

    if (isEscaped || missingProgramExitCode != TEST_NOT_RUN_EXIT_CODE)
    {
        printf("FAIL: a program that could not start did not end its child with %d\n", TEST_NOT_RUN_EXIT_CODE);
        failures++;
    }

    unlink(TEST_ESCAPED_MARKER_FILE);

    // Pane A stays open while pane B's shell lists every terminal a program it starts
    // could use that is not its own. A shell keeps copies of its own (bash on 255)
    // and internal ones it closes for what it starts, which `tty` cannot name; so a
    // terminal counts when it has a name, and that name is not the shell's.
    char listingFile[] = "/tmp/pty_pane_handles_XXXXXX";
    int listingFd = mkstemp(listingFile);

    if (listingFd < 0)
    {
        fprintf(stderr, "FAIL: no temporary file\n");
        return 2;
    }

    close(listingFd);

    PtyHandle *paneA = open_pane("sh", "stty -echo raw; exec sleep 10", false);

    char script[1024];

    snprintf(script, sizeof(script),
             "stty -echo raw; own=$(tty); fd=3; while [ $fd -lt 256 ]; do "
             "if [ -t $fd ] 2>/dev/null; then name=$(eval \"tty <&$fd\"); "
             "[ -n \"$name\" ] && [ \"$name\" != \"$own\" ] && echo \"$fd $name\" >> %s; fi; "
             "fd=$((fd + 1)); done; exit 0",
             listingFile);

    PtyHandle *paneB = open_pane("sh", script, false);

    wait_until_gone(pty_getpid(paneB));

    FILE *listing = fopen(listingFile, "r");
    int foreignTerminalCount = 0;
    char line[64];

    while (listing != NULL && fgets(line, sizeof(line), listing) != NULL)
    {
        printf("  pane B's shell holds fd %s", line);
        foreignTerminalCount++;
    }

    if (listing != NULL)
    {
        fclose(listing);
    }

    unlink(listingFile);

    printf("terminals pane B's shell holds besides its own: %d\n", foreignTerminalCount);

    if (foreignTerminalCount != 0)
    {
        printf("FAIL: a shell holds another pane's terminal\n");
        failures++;
    }

    kill(pty_getpid(paneA), SIGKILL);

    // A signal the app handles without SA_RESTART interrupts the pane's waits. The
    // pane must go on: no end of its output, no exit reported for a running child.
    PtyHandle *signaledPane = open_pane("sh", "stty -echo raw; while :; do printf x; sleep 0.02; done", false);

    struct sigaction interruptingAction;

    memset(&interruptingAction, 0, sizeof(interruptingAction));
    interruptingAction.sa_handler = ignore_signal;
    sigaction(SIGUSR1, &interruptingAction, NULL);

    usleep(200 * 1000);
    __atomic_store_n(&lastExitCode, -1, __ATOMIC_SEQ_CST);

    for (int i = 0; i < TEST_SIGNAL_ROUNDS; i++)
    {
        signal_other_threads(SIGUSR1);
        usleep(2 * 1000);
    }

    long long bytesAfterSignals = __atomic_load_n(&receivedByteCount, __ATOMIC_SEQ_CST);

    usleep(300 * 1000);

    long long bytesLater = __atomic_load_n(&receivedByteCount, __ATOMIC_SEQ_CST);
    bool isSignaledChildAlive = kill(pty_getpid(signaledPane), 0) == 0;
    long long exitCodeAfterSignals = __atomic_load_n(&lastExitCode, __ATOMIC_SEQ_CST);

    printf("after %d rounds of signals: child alive: %s, output still arriving: %s, exit reported: %lld\n",
           TEST_SIGNAL_ROUNDS, isSignaledChildAlive ? "yes" : "no", bytesLater > bytesAfterSignals ? "yes" : "no",
           exitCodeAfterSignals);

    if (!isSignaledChildAlive || bytesLater <= bytesAfterSignals || exitCodeAfterSignals != -1)
    {
        printf("FAIL: a signal that interrupted the pane's waits ended the pane\n");
        failures++;
    }

    kill(pty_getpid(signaledPane), SIGKILL);

    if (failures == 0)
    {
        printf("PASS\n");
    }

    return failures == 0 ? 0 : 1;
}
