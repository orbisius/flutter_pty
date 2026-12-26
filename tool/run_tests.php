<?php
// Runs the fork's checks with one command and prints one line per check: each C test in test/ on
// this machine, and with --docker-image in that Linux image too, then `dart analyze lib` and the
// example app's integration test in a copy of the repo, because `flutter pub get` rewrites files in
// the checkout. One failing check never stops the others; the run exits 1 when any check failed.
//
// From the repo root:
//
//   php tool/run_tests.php
//   php tool/run_tests.php --docker-image=orb_builder:ubuntu-22.04
//   php tool/run_tests.php --skip-example

class Flutter_Pty_Test_Runner
{
    const C_TEST_TIMEOUT_SECONDS = 120;

    // A first `docker run` of an image, or a first `flutter pub get`, can take minutes.
    const TOOL_TIMEOUT_SECONDS = 900;

    // The example's integration test builds the example app before it runs.
    const EXAMPLE_TIMEOUT_SECONDS = 1800;

    const WORK_DIR_PREFIX = 'flutter_pty_tests_';

    // Left out of the copy: git's own data and everything a build or a resolve makes again.
    const SKIPPED_ENTRIES = ['.git', '.dart_tool', 'build', '.swiftpm'];

    public static function parseArgs($args)
    {
        $params = [
            'docker_image' => '',
            'is_example_skipped' => false,
        ];

        foreach (array_slice($args, 1) as $arg) {
            if ($arg == '--skip-example') {
                $params['is_example_skipped'] = true;
                continue;
            }

            // orb_builder:ubuntu-22.04, or registry.example/team/builder:22.04
            if (preg_match('#^--docker-image=([\w.:/\-]+)$#', $arg, $matches)) {
                $params['docker_image'] = $matches[1];
                continue;
            }

            throw new RuntimeException("unknown argument {$arg}; known: --docker-image=<image>, --skip-example");
        }

        return $params;
    }

    /**
     * Runs one program, never through a shell, and returns what happened: its exit code, how long
     * it took and its last lines of output, or that it ran out of time.
     */
    public static function runCommand($inp_params)
    {
        $result = ['status' => false, 'code' => '', 'message' => '', 'data' => []];
        $log_file = $inp_params['log_file'];
        $descriptors = [0 => ['file', '/dev/null', 'r'], 1 => ['file', $log_file, 'w'], 2 => ['file', $log_file, 'a']];
        $start_ts = microtime(true);
        $process = proc_open($inp_params['command'], $descriptors, $pipes, $inp_params['cwd']);

        if (!is_resource($process)) {
            $result['code'] = 'not_started';
            $result['message'] = "cannot start {$inp_params['command'][0]}";

            return $result;
        }

        $deadline_ts = $start_ts + $inp_params['timeout_seconds'];
        $status = proc_get_status($process);

        while ($status['running'] && microtime(true) < $deadline_ts) {
            usleep(100000);
            $status = proc_get_status($process);
        }

        if ($status['running']) {
            proc_terminate($process);
            $result['code'] = 'timed_out';
            $result['message'] = "still running after {$inp_params['timeout_seconds']} s";
        }

        $exit_code = $status['running'] ? -1 : $status['exitcode'];
        proc_close($process);
        $output_lines = file($log_file, FILE_IGNORE_NEW_LINES);

        if (empty($output_lines)) {
            $output_lines = [];
        }

        $result['data'] = [
            'exit_code' => $exit_code,
            'seconds' => microtime(true) - $start_ts,
            'last_lines' => array_slice($output_lines, -3),
        ];

        if ($exit_code === 0) {
            $result['status'] = true;
        } elseif (empty($result['code'])) {
            $result['code'] = 'failed';
            $result['message'] = "exit code {$exit_code}";
        }

        return $result;
    }

    // Each step is checked before the next runs, so a compile that failed is never run.
    public static function runSteps($inp_params)
    {
        $result = ['status' => true, 'code' => '', 'message' => '', 'data' => ['seconds' => 0]];

        foreach ($inp_params['steps'] as $step) {
            $step['log_file'] = $inp_params['log_file'];
            $step_result = Flutter_Pty_Test_Runner::runCommand($step);

            if (!empty($step_result['data']['seconds'])) {
                $result['data']['seconds'] += $step_result['data']['seconds'];
            }

            if (!$step_result['status']) {
                $result = $step_result;
                $result['message'] = "{$step['command'][0]}: {$step_result['message']}";

                return $result;
            }
        }

        return $result;
    }

    public static function printResult($inp_params)
    {
        $check_result = $inp_params['result'];
        $seconds = empty($check_result['data']['seconds']) ? 0 : $check_result['data']['seconds'];

        if ($check_result['status']) {
            printf("PASS %-44s %7.1f s\n", $inp_params['label'], $seconds);

            return;
        }

        printf("FAIL %-44s %7.1f s  %s\n", $inp_params['label'], $seconds, $check_result['message']);
        $last_lines = empty($check_result['data']['last_lines']) ? [] : $check_result['data']['last_lines'];

        foreach ($last_lines as $line) {
            echo "     | {$line}\n";
        }
    }

    // Symlinks are copied as links, so a link never pulls in what it points at.
    public static function copyDir($inp_params)
    {
        $result = ['status' => false, 'code' => '', 'message' => '', 'data' => []];
        $from_dir = $inp_params['from_dir'];
        $to_dir = $inp_params['to_dir'];

        if (!mkdir($to_dir, 0700)) {
            $result['code'] = 'not_created';
            $result['message'] = "cannot create {$to_dir}";

            return $result;
        }

        foreach (scandir($from_dir) as $entry) {
            if ($entry == '.' || $entry == '..' || in_array($entry, Flutter_Pty_Test_Runner::SKIPPED_ENTRIES)) {
                continue;
            }

            $from_entry = "{$from_dir}/{$entry}";
            $to_entry = "{$to_dir}/{$entry}";

            if (is_link($from_entry)) {
                $is_copied = symlink(readlink($from_entry), $to_entry);
            } elseif (is_dir($from_entry)) {
                $child_result = Flutter_Pty_Test_Runner::copyDir(['from_dir' => $from_entry, 'to_dir' => $to_entry]);

                if (!$child_result['status']) {
                    return $child_result;
                }

                $is_copied = true;
            } else {
                $is_copied = copy($from_entry, $to_entry);
            }

            if (!$is_copied) {
                $result['code'] = 'not_copied';
                $result['message'] = "cannot copy {$from_entry}";

                return $result;
            }
        }

        $result['status'] = true;

        return $result;
    }

    /**
     * Deletes the run's work folder, and refuses any folder that is not one this runner made in
     * the system's temp folder.
     */
    public static function removeWorkDir($work_dir)
    {
        $result = ['status' => false, 'code' => '', 'message' => '', 'data' => []];
        $temp_dir = realpath(sys_get_temp_dir());
        $real_work_dir = realpath($work_dir);
        $work_dir_start = $temp_dir . '/' . Flutter_Pty_Test_Runner::WORK_DIR_PREFIX;

        if (empty($real_work_dir) || (strpos($real_work_dir, $work_dir_start) !== 0)) {
            $result['code'] = 'refused';
            $result['message'] = "refusing to delete {$work_dir}: not this runner's work folder";

            return $result;
        }

        $result = Flutter_Pty_Test_Runner::removeEntry($real_work_dir);

        return $result;
    }

    // A link is removed as a link and never followed.
    public static function removeEntry($entry)
    {
        $result = ['status' => false, 'code' => '', 'message' => '', 'data' => []];

        if (is_dir($entry) && !is_link($entry)) {
            foreach (scandir($entry) as $child) {
                if ($child == '.' || $child == '..') {
                    continue;
                }

                $child_result = Flutter_Pty_Test_Runner::removeEntry("{$entry}/{$child}");

                if (!$child_result['status']) {
                    return $child_result;
                }
            }

            $is_removed = rmdir($entry);
        } else {
            $is_removed = unlink($entry);
        }

        if (!$is_removed) {
            $result['code'] = 'not_removed';
            $result['message'] = "cannot remove {$entry}";

            return $result;
        }

        $result['status'] = true;

        return $result;
    }

    public static function stderr($msg)
    {
        fwrite(STDERR, "run_tests: {$msg}\n");
    }
}

// Runs only when started directly, so another script can load the class.
if (realpath($_SERVER['SCRIPT_FILENAME']) == __FILE__) {
    $exit_code = 1;
    $work_dir = '';

    try {
        $params = Flutter_Pty_Test_Runner::parseArgs($argv);
        $repo_dir = dirname(__DIR__);
        $c_test_files = glob("{$repo_dir}/test/*.c");

        if (empty($c_test_files)) {
            throw new RuntimeException("no C tests in {$repo_dir}/test");
        }

        $work_dir = sys_get_temp_dir() . '/' . Flutter_Pty_Test_Runner::WORK_DIR_PREFIX . getmypid() . '_' . time();

        if (!mkdir($work_dir, 0700)) {
            throw new RuntimeException("cannot create {$work_dir}");
        }

        $log_file = "{$work_dir}/check.log";
        $failure_count = 0;
        $checks = [];

        foreach ($c_test_files as $c_test_file) {
            $test_name = basename($c_test_file, '.c');
            $local_binary = "{$work_dir}/{$test_name}";
            $compile_command = ['cc', '-Wall', '-I', 'src', '-I', 'src/include', '-o', $local_binary, "test/{$test_name}.c", 'src/flutter_pty.c'];
            $checks[] = [
                'label' => "C test {$test_name}",
                'steps' => [
                    ['command' => $compile_command, 'cwd' => $repo_dir, 'timeout_seconds' => Flutter_Pty_Test_Runner::TOOL_TIMEOUT_SECONDS],
                    ['command' => [$local_binary], 'cwd' => $work_dir, 'timeout_seconds' => Flutter_Pty_Test_Runner::C_TEST_TIMEOUT_SECONDS],
                ],
            ];

            if (empty($params['docker_image'])) {
                continue;
            }

            // Two runs, so the compile is checked before the test runs; the binary waits in the
            // work folder between them.
            $docker_out_dir = "{$work_dir}/docker";

            if (!is_dir($docker_out_dir) && !mkdir($docker_out_dir, 0700)) {
                throw new RuntimeException("cannot create {$docker_out_dir}");
            }

            $docker_base = ['docker', 'run', '--rm', '--network', 'none', '-v', "{$repo_dir}:/fork:ro", '-v', "{$docker_out_dir}:/out", '-w', '/fork', $params['docker_image']];
            $checks[] = [
                'label' => "C test {$test_name} in {$params['docker_image']}",
                'steps' => [
                    ['command' => array_merge($docker_base, ['cc', '-Wall', '-I', 'src', '-I', 'src/include', '-o', "/out/{$test_name}", "test/{$test_name}.c", 'src/flutter_pty.c']), 'cwd' => $repo_dir, 'timeout_seconds' => Flutter_Pty_Test_Runner::TOOL_TIMEOUT_SECONDS],
                    ['command' => array_merge($docker_base, ["/out/{$test_name}"]), 'cwd' => $repo_dir, 'timeout_seconds' => Flutter_Pty_Test_Runner::C_TEST_TIMEOUT_SECONDS],
                ],
            ];
        }

        $copy_dir = "{$work_dir}/repo";
        $copy_result = Flutter_Pty_Test_Runner::copyDir(['from_dir' => $repo_dir, 'to_dir' => $copy_dir]);

        if (!$copy_result['status']) {
            throw new RuntimeException($copy_result['message']);
        }

        $checks[] = [
            'label' => 'dart analyze lib',
            'steps' => [
                ['command' => ['flutter', 'pub', 'get'], 'cwd' => $copy_dir, 'timeout_seconds' => Flutter_Pty_Test_Runner::TOOL_TIMEOUT_SECONDS],
                ['command' => ['dart', 'analyze', 'lib'], 'cwd' => $copy_dir, 'timeout_seconds' => Flutter_Pty_Test_Runner::TOOL_TIMEOUT_SECONDS],
            ],
        ];

        if (!$params['is_example_skipped']) {
            // Flutter's desktop device ids: macos, linux, windows.
            $example_device = strtolower(PHP_OS_FAMILY);

            if (PHP_OS_FAMILY == 'Darwin') {
                $example_device = 'macos';
            }

            $checks[] = [
                'label' => "example integration test on {$example_device}",
                'steps' => [
                    ['command' => ['flutter', 'pub', 'get'], 'cwd' => "{$copy_dir}/example", 'timeout_seconds' => Flutter_Pty_Test_Runner::TOOL_TIMEOUT_SECONDS],
                    ['command' => ['flutter', 'test', 'integration_test', '-d', $example_device], 'cwd' => "{$copy_dir}/example", 'timeout_seconds' => Flutter_Pty_Test_Runner::EXAMPLE_TIMEOUT_SECONDS],
                ],
            ];
        }

        foreach ($checks as $check) {
            $check_result = Flutter_Pty_Test_Runner::runSteps(['steps' => $check['steps'], 'log_file' => $log_file]);
            Flutter_Pty_Test_Runner::printResult(['label' => $check['label'], 'result' => $check_result]);

            if (!$check_result['status']) {
                $failure_count++;
            }
        }

        $check_count = count($checks);
        echo "{$check_count} checks, {$failure_count} failed\n";
        $exit_code = empty($failure_count) ? 0 : 1;
    } catch (Throwable $e) {
        Flutter_Pty_Test_Runner::stderr($e->getMessage());
    } finally {
        // A work folder that cannot be removed is reported, and fails the run, rather than left
        // behind in silence.
        if (!empty($work_dir) && is_dir($work_dir)) {
            $remove_result = Flutter_Pty_Test_Runner::removeWorkDir($work_dir);

            if (!$remove_result['status']) {
                Flutter_Pty_Test_Runner::stderr($remove_result['message']);
                $exit_code = 1;
            }
        }

        exit($exit_code);
    }
}
