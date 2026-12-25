// Proves that output piling up in the pty reaches the app in fewer, larger messages,
// whole and in order, and that a short output with nothing behind it still goes out at
// once.
//
// Before: a macOS pty hands over at most 1 KB per read, however much waits behind it, so
// every kilobyte of output was a message, and every message costs the app the same fixed
// work: on an Intel Mac 13.6 MB took about 13,500 messages and the app drained it in
// 980 ms; gathered, 325 messages and 473 ms. On Linux one read already takes about 4 KB,
// so there the first check passes before the fix too.
//
// Build and run from the repo root:
//
//   cc -I src -I src/include -o /tmp/pty_gather_reads test/gather_reads.c src/flutter_pty.c && /tmp/pty_gather_reads
//
// Exits non-zero and says which expectation failed, so it is usable as a gate.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>

#include "flutter_pty.h"
#include "dart_api_dl.h"

// Far more than a pty holds at once, so it is read in many messages.
#define TEST_FLOOD_BYTES 1048576

// The most one macOS read takes, so the old reader sent at least one message per this
// many bytes.
#define TEST_MACOS_READ_BYTES 1024

// Stands in for the app parsing a message, so output piles up in the pty the way it
// does under a real flood. Long enough that `cat` keeps ahead of the reader on a busy
// machine too.
#define TEST_PARSE_PAUSE_MICROSECONDS 2000

// The short output is followed by this pause, and must arrive well before it ends.
#define TEST_SHORT_OUTPUT_PAUSE_SECONDS 2

#define TEST_SHORT_OUTPUT_LATEST_MILLISECONDS 1000

#define TEST_WAIT_LIMIT_MILLISECONDS 60000

#define TEST_FLOOD_FILE_TEMPLATE "/tmp/pty_gather_reads_XXXXXX"

// No Dart here. Messages are counted and checked as they arrive, so the checks can see
// how a pane delivered its output.
static long long receivedByteCount = 0;

static long long messageCount = 0;

static long long firstMessageBytes = 0;

static double firstMessageMilliseconds = 0;

static double paneStartMilliseconds = 0;

static bool isCheckingPattern = false;

static long long patternMismatchCount = 0;

static int parsePauseMicroseconds = 0;

static double now_milliseconds(void)
{
    struct timeval now;

    gettimeofday(&now, NULL);

    // Seconds and microseconds, to milliseconds.
    double milliseconds = now.tv_sec * 1000.0 + now.tv_usec / 1000.0;

    return milliseconds;
}

// The byte at `offset` in the flood file, a pattern a misplaced or repeated piece breaks.
static char pattern_byte(long long offset)
{
    char patternByte = (char)('a' + offset % 26);

    return patternByte;
}

static bool ignore_exit_code(Dart_Port_DL port, int64_t message)
{
    (void)port;
    (void)message;

    return true;
}

static bool count_message(Dart_Port_DL port, Dart_CObject *message)
{
    (void)port;

    if (message->type != Dart_CObject_kTypedData)
    {
        return true;
    }

    long long length = message->value.as_typed_data.length;
    long long previousCount = __atomic_fetch_add(&messageCount, 1, __ATOMIC_SEQ_CST);
    long long offset = __atomic_fetch_add(&receivedByteCount, length, __ATOMIC_SEQ_CST);

    if (previousCount == 0)
    {
        firstMessageBytes = length;
        firstMessageMilliseconds = now_milliseconds() - paneStartMilliseconds;
    }

    if (isCheckingPattern)
    {
        uint8_t *bytes = message->value.as_typed_data.values;

        for (long long i = 0; i < length; i++)
        {
            if ((char)bytes[i] != pattern_byte(offset + i))
            {
                patternMismatchCount++;
            }
        }
    }

    if (parsePauseMicroseconds > 0)
    {
        usleep(parsePauseMicroseconds);
    }

    return true;
}

// A pane running `script` in sh. `stty -echo raw` keeps the terminal from echoing or
// changing what the script prints, so the byte counts are exact.
static PtyHandle *open_pane(char *script)
{
    char *arguments[] = {"sh", "-c", script, NULL};

    PtyOptions options;

    memset(&options, 0, sizeof(options));

    options.rows = 24;
    options.cols = 80;
    options.executable = "sh";
    options.arguments = arguments;
    options.ackRead = false;

    __atomic_store_n(&receivedByteCount, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&messageCount, 0, __ATOMIC_SEQ_CST);
    paneStartMilliseconds = now_milliseconds();

    PtyHandle *handle = pty_create(&options);

    if (handle == NULL)
    {
        fprintf(stderr, "FAIL: pty_create returned NULL\n");
        exit(2);
    }

    return handle;
}

static void wait_for_bytes(long long expectedBytes)
{
    double deadline = now_milliseconds() + TEST_WAIT_LIMIT_MILLISECONDS;

    while (__atomic_load_n(&receivedByteCount, __ATOMIC_SEQ_CST) < expectedBytes && now_milliseconds() < deadline)
    {
        usleep(10 * 1000);
    }
}

// `cat` of a file writes large blocks, whatever else the machine is doing.
static int write_flood_file(char *floodFile)
{
    int floodFd = mkstemp(floodFile);

    if (floodFd < 0)
    {
        return -1;
    }

    char block[4096];
    long long offset = 0;

    while (offset < TEST_FLOOD_BYTES)
    {
        for (size_t i = 0; i < sizeof(block); i++)
        {
            block[i] = pattern_byte(offset + (long long)i);
        }

        if (write(floodFd, block, sizeof(block)) != (ssize_t)sizeof(block))
        {
            close(floodFd);
            return -1;
        }

        offset += sizeof(block);
    }

    close(floodFd);

    return 0;
}

int main(void)
{
    Dart_PostInteger_DL = ignore_exit_code;
    Dart_PostCObject_DL = count_message;

    int failures = 0;

    char floodFile[] = TEST_FLOOD_FILE_TEMPLATE;

    if (write_flood_file(floodFile) != 0)
    {
        fprintf(stderr, "FAIL: cannot write the flood file\n");
        return 2;
    }

    char floodScript[128];

    snprintf(floodScript, sizeof(floodScript), "stty -echo raw; cat %s", floodFile);

    isCheckingPattern = true;
    parsePauseMicroseconds = TEST_PARSE_PAUSE_MICROSECONDS;
    open_pane(floodScript);
    wait_for_bytes(TEST_FLOOD_BYTES);
    unlink(floodFile);
    isCheckingPattern = false;
    parsePauseMicroseconds = 0;

    long long floodBytes = __atomic_load_n(&receivedByteCount, __ATOMIC_SEQ_CST);
    long long floodMessages = __atomic_load_n(&messageCount, __ATOMIC_SEQ_CST);
    long long oneReadMessages = TEST_FLOOD_BYTES / TEST_MACOS_READ_BYTES;

    printf("flood: %lld bytes in %lld messages, %lld out of place\n", floodBytes, floodMessages, patternMismatchCount);

    if (floodMessages >= oneReadMessages)
    {
        printf("FAIL: %lld messages, no fewer than one per macOS read (%lld)\n", floodMessages, oneReadMessages);
        failures++;
    }

    if (floodBytes != TEST_FLOOD_BYTES)
    {
        printf("FAIL: %lld bytes arrived, not %d\n", floodBytes, TEST_FLOOD_BYTES);
        failures++;
    }

    if (patternMismatchCount != 0)
    {
        printf("FAIL: %lld bytes arrived out of place\n", patternMismatchCount);
        failures++;
    }

    char shortScript[128];

    snprintf(shortScript, sizeof(shortScript), "stty -echo raw; printf ab; sleep %d; printf cd", TEST_SHORT_OUTPUT_PAUSE_SECONDS);

    open_pane(shortScript);
    wait_for_bytes(4);

    printf("short output: first message %lld bytes after %.0f ms\n", firstMessageBytes, firstMessageMilliseconds);

    if (firstMessageBytes != 2)
    {
        printf("FAIL: the first message carries %lld bytes, not the 2 printed before the pause\n", firstMessageBytes);
        failures++;
    }

    if (firstMessageMilliseconds > TEST_SHORT_OUTPUT_LATEST_MILLISECONDS)
    {
        printf("FAIL: the short output waited %.0f ms for more output\n", firstMessageMilliseconds);
        failures++;
    }

    if (failures > 0)
    {
        printf("%d check(s) failed\n", failures);
        return 1;
    }

    printf("all checks passed\n");

    return 0;
}
