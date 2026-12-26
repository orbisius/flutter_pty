#
# To learn more about a Podspec see http://guides.cocoapods.org/syntax/podspec.html.
# Run `pod lib lint flutter_pty.podspec` to validate before publishing.
#
Pod::Spec.new do |s|
  s.name             = 'flutter_pty'
  s.version          = '0.0.1'
  s.summary          = 'A new Flutter FFI plugin project.'
  s.description      = <<-DESC
A new Flutter FFI plugin project.
                       DESC
  s.homepage         = 'http://example.com'
  s.license          = { :file => '../LICENSE' }
  s.author           = { 'Your Company' => 'email@example.com' }

  # The Swift package's sources, so CocoaPods and Swift Package Manager build
  # the same file. Podspec does not support relative paths, which is why the C
  # sources every platform shares, in ../src, are reached through that file.
  s.source           = { :path => '.' }
  s.source_files     = 'flutter_pty/Sources/flutter_pty/**/*'
  s.dependency 'FlutterMacOS'

  s.platform = :osx, '10.11'
  s.pod_target_xcconfig = { 'DEFINES_MODULE' => 'YES' }
  s.swift_version = '5.0'
end
