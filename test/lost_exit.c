// Proves a pane reports its end once, and never a made-up exit code, when something else in
// the app collected the end of its program first.
//
// Before: the exit watcher found nothing to collect and read a status nobody had set, so a
// pane reported a random exit code and now and then none at all, which left the app waiting
// for a pane that had ended.
//
// Build and run from the repo root:
//
//   cc -I src -I src/include -o /tmp/pty_lost_exit test/lost_exit.c src/flutter_pty.c &&/tmp/pty_lost_exit
//
// Exits non-zero and says which expectation failed, so it is usable as a gate.

#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "flutter_pty.h"
#include "dart_api_dl.h"

// Enough panes that some are lost to the collector and some are not.
#define TEST_PANE_COUNT 40

// What every program here ends with: neither 0, which memory often holds, nor the
// value for an unknown code.
#define TEST_EXIT_CODE 3

// What a pane reports when its real exit code is lost, as `Pty.exitCode` documents.
#define TEST_UNKNOWN_EXIT_CODE -256

// How long a pane may take to report its end, in steps of 10 ms.
#define TEST_REPORT_WAIT_STEPS 500

typedef struct EndReports
{
    int realCodeCount;

    int unknownCodeCount;

    int wrongCodeCount;

    int missingCount;

    int repeatedCount;

} EndReports;

// No Dart here. A pane's port is its place in these two.
static int reportCounts[TEST_PANE_COUNT];

static long long reportedCodes[TEST_PANE_COUNT];

static bool record_exit_code(Dart_Port_DL port, int64_t message)
{
    __atomic_store_n(&reportedCodes[port], message, __ATOMIC_SEQ_CST);
    __atomic_fetch_add(&reportCounts[port], 1, __ATOMIC_SEQ_CST);

    return true;
}

static bool drop_output(Dart_Port_DL port, Dart_CObject *message)
{
    return true;
}

// Collects the end of every child the app has, as another library in it may.
static void *collect_every_child(void *arg)
{
    bool *isStopped = (bool *)arg;

    while (!__atomic_load_n(isStopped, __ATOMIC_SEQ_CST))
    {
        // Fails at once while there is no child to wait for.
        if (wait(NULL) < 0)
        {
            usleep(100);
        }
    }

    return NULL;
}

// Opens the panes, waits for each to report its end, and counts what they reported.
static EndReports run_panes(void)
{
    char *arguments[] = {"sh", "-c", "exit 3", NULL};

    EndReports reports;

    memset(&reports, 0, sizeof(reports));
    memset(reportCounts, 0, sizeof(reportCounts));

    for (int i = 0; i < TEST_PANE_COUNT; i++)
    {
        PtyOptions options;

        memset(&options, 0, sizeof(options));

        options.rows = 24;
        options.cols = 80;
        options.executable = "sh";
        options.arguments = arguments;
        options.exit_port = i;

        if (pty_create(&options) == NULL)
        {
            printf("FAIL: pty_create returned NULL\n");
            _exit(2);
        }
    }

    for (int i = 0; i < TEST_PANE_COUNT; i++)
    {
        for (int step = 0; step < TEST_REPORT_WAIT_STEPS && __atomic_load_n(&reportCounts[i], __ATOMIC_SEQ_CST) == 0; step++)
        {
            usleep(10 * 1000);
        }
    }

    // A second report would come right behind the first.
    usleep(100 * 1000);

    for (int i = 0; i < TEST_PANE_COUNT; i++)
    {
        int reportCount = __atomic_load_n(&reportCounts[i], __ATOMIC_SEQ_CST);
        long long exitCode = __atomic_load_n(&reportedCodes[i], __ATOMIC_SEQ_CST);

        if (reportCount == 0)
        {
            reports.missingCount++;
            continue;
        }

        if (reportCount > 1)
        {
            reports.repeatedCount++;
        }

        if (exitCode == TEST_EXIT_CODE)
        {
            reports.realCodeCount++;
        }
        else if (exitCode == TEST_UNKNOWN_EXIT_CODE)
        {
            reports.unknownCodeCount++;
        }
        else
        {
            reports.wrongCodeCount++;
        }
    }

    return reports;
}

// Prints what the panes reported, and returns 1 when one of them reported something no
// case allows: a made-up code, no end, or two of them.
static int check_reports(const char *caseName, EndReports reports)
{
    printf("%s: %d real codes, %d unknown, %d wrong, %d never reported, %d reported twice\n", caseName,
           reports.realCodeCount, reports.unknownCodeCount, reports.wrongCodeCount, reports.missingCount, reports.repeatedCount);

    if (reports.wrongCodeCount + reports.missingCount + reports.repeatedCount > 0)
    {
        printf("FAIL: %s: a pane did not report its end truthfully, once\n", caseName);

        return 1;
    }

    return 0;
}

int main(void)
{
    Dart_PostInteger_DL = record_exit_code;
    Dart_PostCObject_DL = drop_output;

    int failures = 0;

    EndReports undisturbed = run_panes();

    failures += check_reports("nothing else collects", undisturbed);

    if (undisturbed.realCodeCount != TEST_PANE_COUNT)
    {
        printf("FAIL: a pane nobody disturbed lost its exit code\n");
        failures++;
    }

    bool isStopped = false;
    pthread_t collector;

    if (pthread_create(&collector, NULL, &collect_every_child, &isStopped) != 0)
    {
        printf("FAIL: no thread to collect the children\n");

        return 2;
    }

    EndReports raced = run_panes();

    __atomic_store_n(&isStopped, true, __ATOMIC_SEQ_CST);
    pthread_join(collector, NULL);

    failures += check_reports("another thread collects too", raced);

    // Who wins above is chance. With SIGCHLD ignored the system collects every child
    // itself, so here no pane can have its code.
    signal(SIGCHLD, SIG_IGN);

    EndReports collectedBySystem = run_panes();

    failures += check_reports("the system collects", collectedBySystem);

    if (collectedBySystem.unknownCodeCount != TEST_PANE_COUNT)
    {
        printf("FAIL: a pane whose exit code was lost did not say so\n");
        failures++;
    }

    if (failures == 0)
    {
        printf("PASS\n");
    }

    return failures == 0 ? 0 : 1;
}
