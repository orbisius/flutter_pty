// Proves a pane's program still gets its terminal on 0, 1 and 2 when the app itself
// runs without a stdin or stdout, as some launchers start it.
//
// The pane's end of the terminal then lands on one of those low numbers, and a
// close-on-exec flag left on it would take the terminal away from the program at
// its exec.
//
// Build and run from the repo root:
//
//   cc -I src -I src/include -o /tmp/pty_without_stdio test/pane_without_stdio.c src/flutter_pty.c && /tmp/pty_without_stdio
//
// Exits non-zero when the program lost its terminal. Reports on stderr, since
// stdout is closed on purpose.

#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "flutter_pty.h"
#include "dart_api_dl.h"

#define TEST_MARKER_FILE "/tmp/pty_without_stdio_ok"

// No Dart here: what the library posts to it goes nowhere.
static bool post_integer_nowhere(Dart_Port_DL port, int64_t message)
{
    return true;
}

static bool post_object_nowhere(Dart_Port_DL port, Dart_CObject *message)
{
    return true;
}

int main(void)
{
    Dart_PostInteger_DL = post_integer_nowhere;
    Dart_PostCObject_DL = post_object_nowhere;

    unlink(TEST_MARKER_FILE);

    close(STDIN_FILENO);
    close(STDOUT_FILENO);

    char *arguments[] = {"sh", "-c", "stty -echo raw; [ -t 0 ] && [ -t 1 ] && [ -t 2 ] && : > " TEST_MARKER_FILE "; exit 0", NULL};

    PtyOptions options;

    memset(&options, 0, sizeof(options));

    options.rows = 24;
    options.cols = 80;
    options.executable = "sh";
    options.arguments = arguments;

    PtyHandle *handle = pty_create(&options);

    if (handle == NULL)
    {
        fprintf(stderr, "FAIL: pty_create returned NULL\n");
        return 2;
    }

    // The library's own thread reaps the child; this waits until it has.
    for (int i = 0; i < 300 && kill(pty_getpid(handle), 0) == 0; i++)
    {
        usleep(10 * 1000);
    }

    bool hasTerminal = access(TEST_MARKER_FILE, F_OK) == 0;

    unlink(TEST_MARKER_FILE);

    if (!hasTerminal)
    {
        fprintf(stderr, "FAIL: the program lost its terminal on 0, 1 or 2\n");
        return 1;
    }

    fprintf(stderr, "PASS: the program had its terminal on 0, 1 and 2\n");

    return 0;
}
