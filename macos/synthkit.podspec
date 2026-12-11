#
# To learn more about a Podspec see http://guides.cocoapods.org/syntax/podspec.html.
# Run `pod lib lint synthkit.podspec` to validate before publishing.
#
Pod::Spec.new do |s|
  s.name             = 'synthkit'
  s.version          = '0.1.1'
  s.summary          = 'Cross-platform Flutter synth plugin for note playback and scheduling.'
  s.description      = <<-DESC
Cross-platform Flutter synth plugin for note playback, envelopes, filters, and beat scheduling.
                       DESC
  s.homepage         = 'https://taalaydev.github.io/synthkit/'
  s.license          = { :file => '../LICENSE' }
  s.author           = { 'TaalayDev' => 'a.u.taalay@gmail.com' }

  s.source           = { :path => '.' }
  s.source_files = 'Classes/**/*'
  s.static_framework = true
  s.resource_bundles = {'synthkit_privacy' => ['Resources/PrivacyInfo.xcprivacy']}

  s.dependency 'FlutterMacOS'

  s.platform = :osx, '10.15'
  s.pod_target_xcconfig = { 'DEFINES_MODULE' => 'YES' }
  s.swift_version = '5.0'
end
