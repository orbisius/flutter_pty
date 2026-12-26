import 'dart:async';
import 'dart:convert';
import 'dart:io';
import 'dart:typed_data';

import 'package:flutter_pty/flutter_pty.dart';
import 'package:flutter_test/flutter_test.dart';

String get shell {
  if (Platform.isWindows) {
    return 'cmd.exe';
  }

  if (Platform.isLinux || Platform.isMacOS) {
    return 'bash';
  }

  return 'sh';
}

extension StringToUtf8 on String {
  Uint8List toUtf8() {
    return Uint8List.fromList(
      utf8.encode(this),
    );
  }
}

final nl = Platform.isWindows ? '\r\n' : '\n';

class OutputCollector {
  final Pty pty;

  OutputCollector(this.pty) {
    subscription = pty.output
        .cast<List<int>>()
        .transform(const Utf8Decoder())
        .listen(buffer.write);
  }

  final StringBuffer buffer = StringBuffer();

  late StreamSubscription subscription;

  String get output => buffer.toString();

  late final done = subscription.asFuture();

  Future<void> waitForFirstChunk() async {
    while (buffer.isEmpty) {
      await Future.delayed(const Duration(milliseconds: 100));
    }
  }

  Future<void> waitForOutput(Pattern pattern) async {
    while (pattern.allMatches(output).isEmpty) {
      await Future.delayed(const Duration(milliseconds: 100));
    }
  }
}

void main() {
  test('Pty works', () async {
    final pty = Pty.start(shell);
    pty.write('random input'.toUtf8());

    expect(await pty.output.first, isNotEmpty);

    pty.kill();
  });

  test('Pty.kill works', () async {
    final pty = Pty.start(shell);
    pty.write('random input'.toUtf8());

    pty.kill();
    expect(await pty.exitCode, isNotNull);
  });

  test('Pty.start can set working directory', () async {
    final tempDir = await Directory.systemTemp.createTemp('flutter_pty_test');

    final pty = Pty.start(shell, workingDirectory: tempDir.path);

    if (Platform.isWindows) {
      pty.write('cd$nl'.toUtf8());
    } else {
      pty.write('pwd$nl'.toUtf8());
    }

    final collector = OutputCollector(pty);
    await collector.waitForOutput(tempDir.path);

    pty.kill();
  });

  test('Pty.start can set environment variables', () async {
    final pty = Pty.start(shell, environment: {'TEST_ENV': 'test'});

    if (Platform.isWindows) {
      pty.write('echo %TEST_ENV%$nl'.toUtf8());
    } else {
      pty.write('echo \$TEST_ENV$nl'.toUtf8());
    }

    final collector = OutputCollector(pty);

    await collector.waitForOutput('test');

    pty.kill();
  });

  test('Pty.start can set multiple environment variables', () async {
    final pty = Pty.start(
      shell,
      environment: {
        'TEST_ENV1': 'test1',
        'TEST_ENV2': 'test2',
      },
    );

    if (Platform.isWindows) {
      pty.write('echo %TEST_ENV1% %TEST_ENV2%$nl'.toUtf8());
    } else {
      pty.write('echo \$TEST_ENV1 \$TEST_ENV2$nl'.toUtf8());
    }

    final collector = OutputCollector(pty);

    await collector.waitForOutput('test1 test2');

    pty.kill();
  });

  test(
    'Pty.start can set ack read mode',
    _expectReadsToWaitForAcks,
    skip: Platform.isWindows ? 'its script is written for a POSIX sh' : false,
  );
}

// More lines than the reader's 4 read credits, a pause apart, so each is a read of its own while
// a credit is left, and the rest wait in the pty once the credits are spent.
const _ackTestLineCount = 12;

// Long enough after the first line for every line to have been written.
const _ackTestSettleDuration = Duration(milliseconds: 4500);

const _ackTestTimeout = Duration(seconds: 10);

/// Pins what ack mode promises: the reader reads on its credits before any
/// acknowledgement, stops once they are spent, and reads again after one.
Future<void> _expectReadsToWaitForAcks() async {
  // The final sleep keeps the program running: once it ends, the reader no
  // longer waits for acknowledgements.
  final script = 'for i in \$(seq 1 $_ackTestLineCount); do echo line\$i; sleep 0.3; done; sleep 30';
  final pty = Pty.start('sh', arguments: ['-c', script], ackRead: true);
  final collector = OutputCollector(pty);
  final firstLineWait = collector.waitForOutput('line1');

  await firstLineWait.timeout(_ackTestTimeout);
  await Future.delayed(_ackTestSettleDuration);

  final lastLine = 'line$_ackTestLineCount';

  expect(collector.output.contains(lastLine), isFalse);

  // One acknowledgement lets one more read through, which takes all that waits.
  pty.ackRead();

  final lastLineWait = collector.waitForOutput(lastLine);

  await lastLineWait.timeout(_ackTestTimeout);

  pty.kill();
}
