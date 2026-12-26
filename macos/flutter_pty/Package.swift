// swift-tools-version: 5.9

import PackageDescription

let package = Package(
    name: "flutter_pty",
    platforms: [
        .macOS("10.15")
    ],
    products: [
        // Dynamic, so the library ships as a framework of its own that the plugin's
        // Dart code opens by name; a static one would vanish into the app's binary.
        .library(name: "flutter-pty", type: .dynamic, targets: ["flutter_pty"])
    ],
    targets: [
        .target(name: "flutter_pty")
    ]
)
