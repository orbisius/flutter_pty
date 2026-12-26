// Swift Package Manager and CocoaPods both compile only what sits inside the
// plugin's macos folder, while every platform builds the same C sources in src/,
// so this file includes them instead of holding a copy.
#include "../../../../src/flutter_pty.c"
