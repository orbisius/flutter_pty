// Windows: proves a pane starts at once, in a folder with a non-ASCII name, names
// its program once on the command line, quoted when its path has a space, reports
// its exit, and closes its console when it ends.
//
// The pane's program is this test itself, started with `--probe`: it writes the
// command line it was given and a marker into the folder it runs in, so the checks
// read files and do not depend on how the console draws.
//
// Build and run on Windows from the repo root, with MinGW-w64; put the .exe in a
// folder with a space in its name to check the quoting too:
//
//   gcc -I src -I src/include -o pty_windows_pane.exe test/windows_pane.c src/flutter_pty.c && pty_windows_pane.exe
//
// Exits non-zero and says which expectation failed, so it is usable as a gate.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

#include "flutter_pty.h"
#include "dart_api_dl.h"

// The old code slept a whole second before starting the process, on the caller's
// thread; a start this slow means that wait came back.
#define TEST_MAX_START_MILLISECONDS 500

#define TEST_EXIT_CODE 3

#define TEST_PROBE_FLAG "--probe"

// "тест" in UTF-8, as Dart hands every text over.
#define TEST_FOLDER_NAME "pty_test_\xd1\x82\xd0\xb5\xd1\x81\xd1\x82"

// No Dart here. The exit code is kept, so the checks can see it.
static volatile LONG64 lastExitCode = -1;

static bool record_exit_code(Dart_Port_DL port, int64_t message)
{
    InterlockedExchange64(&lastExitCode, message);

    return true;
}

static bool drop_output(Dart_Port_DL port, Dart_CObject *message)
{
    return true;
}

// The pane's side: relative names, so both files land in the folder it runs in.
static int run_probe(void)
{
    FILE *markerStream = fopen("marker.txt", "wb");

    if (markerStream != NULL)
    {
        fclose(markerStream);
    }

    FILE *commandLineStream = fopen("cmdline.txt", "wb");

    if (commandLineStream != NULL)
    {
        fputs(GetCommandLineA(), commandLineStream);
        fclose(commandLineStream);
    }

    return TEST_EXIT_CODE;
}

static int count_occurrences(const char *text, const char *word)
{
    int count = 0;
    const char *found = strstr(text, word);

    while (found != NULL)
    {
        count++;
        found = strstr(found + 1, word);
    }

    return count;
}

int main(int argc, char **argv)
{
    // The LAST argument: with the program named twice, the first one is the program
    // again, and the probe would run the whole test, starting itself without end.
    if (argc > 1 && strcmp(argv[argc - 1], TEST_PROBE_FLAG) == 0)
    {
        return run_probe();
    }

    Dart_PostInteger_DL = record_exit_code;
    Dart_PostCObject_DL = drop_output;

    int failures = 0;

    // Beside the test's own .exe: a fresh Wine setup has no user temp folder.
    char exeFile[MAX_PATH];
    DWORD exeFileLength = GetModuleFileNameA(NULL, exeFile, sizeof(exeFile));
    char *lastSeparator = strrchr(exeFile, '\\');

    if (exeFileLength == 0 || lastSeparator == NULL)
    {
        printf("FAIL: could not find the test's own folder\n");

        return 2;
    }

    char exeName[MAX_PATH];

    snprintf(exeName, sizeof(exeName), "%s", lastSeparator + 1);

    char exeDir[MAX_PATH];

    snprintf(exeDir, sizeof(exeDir), "%.*s", (int)(lastSeparator - exeFile), exeFile);

    char folder[MAX_PATH * 2];

    snprintf(folder, sizeof(folder), "%s\\%s", exeDir, TEST_FOLDER_NAME);

    int wideLength = MultiByteToWideChar(CP_UTF8, 0, folder, -1, NULL, 0);
    WCHAR *wideFolder = malloc((size_t)wideLength * sizeof(WCHAR));

    MultiByteToWideChar(CP_UTF8, 0, folder, -1, wideFolder, wideLength);

    if (!CreateDirectoryW(wideFolder, NULL) && GetLastError() != ERROR_ALREADY_EXISTS)
    {
        printf("FAIL: could not create the test folder %s (%lu)\n", folder, GetLastError());

        return 2;
    }

    printf("test folder: %s\n", folder);

    // An argv, as Dart builds it: the program first.
    char *arguments[] = {exeFile, TEST_PROBE_FLAG, NULL};

    PtyOptions options;

    memset(&options, 0, sizeof(options));

    options.rows = 24;
    options.cols = 120;
    options.executable = exeFile;
    options.arguments = arguments;
    options.working_directory = folder;
    options.ackRead = false;

    DWORD startedAt = GetTickCount();

    PtyHandle *handle = pty_create(&options);

    DWORD startMilliseconds = GetTickCount() - startedAt;

    if (handle == NULL)
    {
        printf("FAIL: pty_create returned NULL (%s)\n", pty_error());

        return 1;
    }

    printf("pty_create returned in %lu ms\n", startMilliseconds);

    if (startMilliseconds > TEST_MAX_START_MILLISECONDS)
    {
        printf("FAIL: starting a pane blocked the caller\n");
        failures++;
    }

    for (int i = 0; i < 1000 && lastExitCode == -1; i++)
    {
        Sleep(10);
    }

    printf("exit code: %lld\n", (long long)lastExitCode);

    if (lastExitCode != TEST_EXIT_CODE)
    {
        printf("FAIL: the exit code was not reported\n");
        failures++;
    }

    WCHAR markerFile[MAX_PATH * 2];
    WCHAR commandLineFile[MAX_PATH * 2];

    swprintf(markerFile, MAX_PATH * 2, L"%ls\\marker.txt", wideFolder);
    swprintf(commandLineFile, MAX_PATH * 2, L"%ls\\cmdline.txt", wideFolder);

    bool hasMarker = GetFileAttributesW(markerFile) != INVALID_FILE_ATTRIBUTES;

    if (!hasMarker)
    {
        printf("FAIL: the pane did not start in the folder with the non-ASCII name\n");
        failures++;
    }

    char commandLine[4096] = "";
    FILE *commandLineStream = _wfopen(commandLineFile, L"rb");

    if (commandLineStream != NULL)
    {
        size_t commandLineLength = fread(commandLine, 1, sizeof(commandLine) - 1, commandLineStream);

        commandLine[commandLineLength] = '\0';
        fclose(commandLineStream);
    }

    printf("command line the pane's program was given: %s\n", commandLine);

    if (count_occurrences(commandLine, exeName) != 1)
    {
        printf("FAIL: the command line did not name the program exactly once\n");
        failures++;
    }

    // A path with a space reaches the program only when the command line quotes it.
    bool hasSpace = strchr(exeFile, ' ') != NULL;

    if (hasSpace && commandLine[0] != '"')
    {
        printf("FAIL: a program path with a space was not quoted\n");
        failures++;
    }

    DeleteFileW(markerFile);
    DeleteFileW(commandLineFile);

    // Closed once the process exited: a late resize must find nothing to resize.
    int resizeResult = pty_resize(handle, 30, 100);

    printf("resize of an ended pane: %d\n", resizeResult);

    if (resizeResult != -1)
    {
        printf("FAIL: the console of an ended pane was still open\n");
        failures++;
    }

    RemoveDirectoryW(wideFolder);
    free(wideFolder);

    if (failures > 0)
    {
        return 1;
    }

    printf("PASS\n");

    return 0;
}
