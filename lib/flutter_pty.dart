import 'dart:async';
import 'dart:ffi';
import 'dart:io';
import 'dart:isolate';
import 'dart:typed_data';

import 'package:ffi/ffi.dart';
import 'package:flutter_pty/src/flutter_pty_bindings_generated.dart';

const _libName = 'flutter_pty';

// A Swift Package Manager build names the library after the package's product,
// which is spelled with a dash.
const _swiftPackageLibName = 'flutter-pty';

final DynamicLibrary _dylib = () {
  if (Platform.isMacOS || Platform.isIOS) {
    // The CocoaPods name first: iOS and every build without Swift Package
    // Manager have only that one, so they open it at the first try.
    try {
      final cocoaPodsLibrary =
          DynamicLibrary.open('$_libName.framework/$_libName');

      return cocoaPodsLibrary;
    } on ArgumentError catch (cocoaPodsError) {
      try {
        final swiftPackageLibrary = DynamicLibrary.open(
          '$_swiftPackageLibName.framework/$_swiftPackageLibName',
        );

        return swiftPackageLibrary;
      } on ArgumentError catch (swiftPackageError) {
        // Both attempts, so a build that has neither says what it looked for
        // under each name, not only under the last one tried.
        final bothFailedError = ArgumentError(
          '${cocoaPodsError.message}; ${swiftPackageError.message}',
        );

        throw bothFailedError;
      }
    }
  }
  if (Platform.isAndroid || Platform.isLinux) {
    return DynamicLibrary.open('lib$_libName.so');
  }
  if (Platform.isWindows) {
    return DynamicLibrary.open('$_libName.dll');
  }
  throw UnsupportedError('Unknown platform: ${Platform.operatingSystem}');
}();

final _bindings = FlutterPtyBindings(_dylib);

final _init = () {
  return _bindings.Dart_InitializeApiDL(NativeApi.initializeApiDLData);
}();

void _ensureInitialized() {
  if (_init != 0) {
    throw StateError('Failed to initialize native bindings');
  }
}

/// Pty represents a process running in a pseudo-terminal.
///
/// To create a Pty, use [Pty.start].
class Pty {
  final String executable;

  final List<String> arguments;

  /// Spawns a process in a pseudo-terminal. The arguments have the same meaning
  /// as in [Process.start].
  /// [ackRead] indicates if the pty should wait for a call to [Pty.ackRead] before sending the next data.
  ///
  /// [replaceEnvironment] makes [environment] the child's WHOLE environment
  /// rather than additions to the inherited one. Off by default, because the
  /// unix child applies [environment] with putenv, which cannot remove a
  /// variable — so without this a caller has no way to keep something in the
  /// parent's environment out of the child. With it on, nothing is inherited
  /// and nothing is seeded here: [environment] is taken as complete, which is
  /// already how the Windows implementation behaves.
  Pty.start(
    this.executable, {
    this.arguments = const [],
    String? workingDirectory,
    Map<String, String>? environment,
    int rows = 25,
    int columns = 80,
    bool ackRead = false,
    bool replaceEnvironment = false,
  }) {
    _ensureInitialized();

    final effectiveEnv = <String, String>{};

    if (!replaceEnvironment) {
      effectiveEnv['TERM'] = 'xterm-256color';
      // Without this, tools like "vi" produce sequences that are not UTF-8 friendly
      effectiveEnv['LANG'] = 'en_US.UTF-8';
    }

    const envValuesToCopy = {
      'LOGNAME',
      'USER',
      'DISPLAY',
      'LC_TYPE',
      'HOME',
      'PATH'
    };

    if (!replaceEnvironment) {
      for (var entry in Platform.environment.entries) {
        if (envValuesToCopy.contains(entry.key)) {
          effectiveEnv[entry.key] = entry.value;
        }
      }
    }

    if (environment != null) {
      for (var entry in environment.entries) {
        effectiveEnv[entry.key] = entry.value;
      }
    }

    // build argv
    final argv = calloc<Pointer<Utf8>>(arguments.length + 2);
    argv.elementAt(0).value = executable.toNativeUtf8();
    for (var i = 0; i < arguments.length; i++) {
      argv.elementAt(i + 1).value = arguments[i].toNativeUtf8();
    }
    argv.elementAt(arguments.length + 1).value = nullptr;

    //build env
    final envp = calloc<Pointer<Utf8>>(effectiveEnv.length + 1);
    for (var i = 0; i < effectiveEnv.length; i++) {
      final entry = effectiveEnv.entries.elementAt(i);
      envp.elementAt(i).value = '${entry.key}=${entry.value}'.toNativeUtf8();
    }
    envp.elementAt(effectiveEnv.length).value = nullptr;

    final options = calloc<PtyOptions>();
    options.ref.rows = rows;
    options.ref.cols = columns;
    options.ref.executable = executable.toNativeUtf8().cast();
    options.ref.arguments = argv.cast();
    options.ref.environment = envp.cast();
    options.ref.stdout_port = _stdoutPort.sendPort.nativePort;
    options.ref.exit_port = _exitPort.sendPort.nativePort;
    options.ref.ackRead = ackRead;
    options.ref.replaceEnvironment = replaceEnvironment;

    if (workingDirectory != null) {
      options.ref.working_directory = workingDirectory.toNativeUtf8().cast();
    } else {
      options.ref.working_directory = nullptr;
    }

    _handle = _bindings.pty_create(options);

    calloc.free(options);

    if (_handle == nullptr) {
      throw StateError('Failed to create PTY: ${_getPtyError()}');
    }

    _exitPort.first.then(_onExitCode);
  }

  final _stdoutPort = ReceivePort();

  final _exitPort = ReceivePort();

  final _exitCodeCompleter = Completer<int>();

  late final Pointer<PtyHandle> _handle;

  /// The output stream from the pseudo-terminal. Note that pseudo-terminals
  /// do not distinguish between stdout and stderr.
  Stream<Uint8List> get output => _stdoutPort.cast();

  /// A `Future` which completes with the exit code of the process
  /// when the process completes.
  ///
  /// The handling of exit codes is platform specific.
  ///
  /// On Linux and OS X a normal exit code will be a positive value in
  /// the range `[0..255]`. If the process was terminated due to a signal
  /// the exit code will be a negative value in the range `[-255..-1]`,
  /// where the absolute value of the exit code is the signal
  /// number. For example, if a process crashes due to a segmentation
  /// violation the exit code will be -11, as the signal SIGSEGV has the
  /// number 11. The value -256 means that the process has ended and its
  /// exit code is not known: something else in the app collected it first,
  /// as Dart does on Linux while a `dart:io` process runs.
  ///
  /// On Windows a process can report any 32-bit value as an exit
  /// code. When returning the exit code this exit code is turned into
  /// a signed value. Some special values are used to report
  /// termination due to some system event. E.g. if a process crashes
  /// due to an access violation the 32-bit exit code is `0xc0000005`,
  /// which will be returned as the negative number `-1073741819`. To
  /// get the original 32-bit value use `(0x100000000 + exitCode) &
  /// 0xffffffff`.
  ///
  /// There is no guarantee that [output] have finished reporting the buffered
  /// output of the process when the returned future completes.
  /// To be sure that all output is captured, wait for the done event on the
  /// streams.
  Future<int> get exitCode => _exitCodeCompleter.future;

  /// The process id of the process running in the pseudo-terminal.
  int get pid => _bindings.pty_getpid(_handle);

  /// Allocated ONCE and reused for every write, because this is the keystroke
  /// path — a struct per character would be an allocation per character. Writes
  /// all come from the one isolate that owns this Pty, so there is no second
  /// writer to race with it.
  late final Pointer<PtyWriteOptions> _writeOptions = calloc<PtyWriteOptions>();

  /// Write data to the pseudo-terminal.
  ///
  /// [bypassLineDiscipline] delivers this write with the terminal's CANONICAL
  /// mode switched off and switches it back afterwards. Canonical mode hands the
  /// program whole lines and cannot hand over one longer than MAX_CANON (1024):
  /// past that the terminal stops accepting input at all, so a paste holding one
  /// long line wedges the session until the program is interrupted. Splitting the
  /// write does NOT avoid it, because the limit is on the LINE, not the write.
  ///
  /// Leave it false for ordinary input — a terminal should not reshape a
  /// program's tty for a keystroke. Windows has no line discipline and ignores it.
  void write(Uint8List data, {bool bypassLineDiscipline = false}) {
    if (data.isEmpty) {
      return;
    }

    final buf = malloc<Int8>(data.length);
    buf.asTypedList(data.length).setAll(0, data);

    _writeOptions.ref.buffer = buf.cast();
    _writeOptions.ref.length = data.length;
    _writeOptions.ref.bypassLineDiscipline = bypassLineDiscipline;

    _bindings.pty_write(_handle, _writeOptions);

    malloc.free(buf);
  }

  /// Resize the pseudo-terminal.
  void resize(int rows, int cols) {
    _bindings.pty_resize(_handle, rows, cols);
  }

  /// Kill the process running in the pseudo-terminal.
  ///
  /// When possible, [signal] will be sent to the process. This includes
  /// Linux and OS X. The default signal is [ProcessSignal.sigterm]
  /// which will normally terminate the process.
  bool kill([ProcessSignal signal = ProcessSignal.sigterm]) {
    return Process.killPid(pid, signal);
  }

  /// indicates that a data chunk has been processed.
  /// This is needed when ackRead is set to true as the pty will wait for this signal to happen
  /// before any additional data is sent.
  void ackRead() {
    _bindings.pty_ack_read(_handle);
  }

  void _onExitCode(dynamic exitCode) {
    _stdoutPort.close();
    _exitPort.close();
    _exitCodeCompleter.complete(exitCode);
  }
}

String? _getPtyError() {
  final error = _bindings.pty_error();

  if (error == nullptr) {
    return null;
  }

  return error.cast<Utf8>().toDartString();
}
