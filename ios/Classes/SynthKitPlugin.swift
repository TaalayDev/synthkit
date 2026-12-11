import AVFoundation
import Flutter
import Foundation
import UIKit

@available(iOS 13.0, *)
public class SynthKitPlugin: NSObject, FlutterPlugin {
  public static func register(with registrar: FlutterPluginRegistrar) {
  }
}

private enum AppleWaveform {
  case sine
  case square
  case triangle
  case sawtooth

  init(ffiCode: Int32) {
    switch ffiCode {
    case 1:
      self = .square
    case 2:
      self = .triangle
    case 3:
      self = .sawtooth
    default:
      self = .sine
    }
  }
}

private struct AppleEnvelopeSpec {
  let attackSeconds: Double
  let decaySeconds: Double
  let sustain: Double
  let releaseSeconds: Double
}

private struct AppleFilterSpec {
  let enabled: Bool
  let cutoffHz: Double
}

private struct AppleSynthSpec {
  let waveform: AppleWaveform
  let volume: Double
  let envelope: AppleEnvelopeSpec
  let filter: AppleFilterSpec
}

private enum SynthKitError: LocalizedError {
  case invalidArguments(String)
  case unknownSynth(String)
  case engineFailure(String)

  var errorDescription: String? {
    switch self {
    case .invalidArguments(let message):
      return message
    case .unknownSynth(let synthId):
      return "Unknown synth id: \(synthId)"
    case .engineFailure(let message):
      return message
    }
  }
}

private func clampUnit(_ value: Double) -> Double {
  max(0, min(1, value))
}

private func polyBlep(_ t: Double, _ dt: Double) -> Double {
  guard dt > 0 else { return 0 }
  if t < dt {
    let x = t / dt
    return x + x - x * x - 1
  }
  if t > 1 - dt {
    let x = (t - 1) / dt
    return x * x + x + x + 1
  }
  return 0
}

private func softClip(_ x: Double) -> Double {
  let threshold = 0.85
  let absX = abs(x)
  if absX <= threshold {
    return x
  }
  let headroom = 1.0 - threshold
  let shaped = threshold + headroom * tanh((absX - threshold) / headroom)
  return x < 0 ? -shaped : shaped
}

@available(iOS 13.0, *)
private struct AppleVoice {
  enum EnvelopeStage {
    case idle
    case attack
    case decay
    case sustain
    case release
  }

  var stage: EnvelopeStage = .idle
  var birthOrder: UInt64 = 0
  var sampleRate: Double = 44_100
  var waveform: AppleWaveform = .sine
  var filterEnabled = false
  var lowpassAlpha: Double = 1
  var frequencyHz: Double = 440
  var amplitude: Double = 0
  var phase: Double = 0
  var filterState: Double = 0
  var activeFrames: Int = 0
  var releaseAfterFrames: Int = 0
  var releaseTriggered = false
  var currentLevel: Double = 0
  var attackFrames: Int = 0
  var decayFrames: Int = 0
  var sustain: Double = 0.75
  var releaseFrames: Int = 0
  var stageFrameIndex: Int = 0
  var stageFrameCount: Int = 0
  var stageStartLevel: Double = 0
  var stageEndLevel: Double = 0

  var isActive: Bool { stage != .idle }
  var isReleasing: Bool { stage == .release }

  mutating func start(
    spec: AppleSynthSpec,
    frequencyHz: Double,
    durationMs: Int,
    velocity: Double,
    sampleRate: Double,
    birthOrder: UInt64
  ) {
    self.sampleRate = max(1, sampleRate)
    self.birthOrder = birthOrder
    self.waveform = spec.waveform
    self.filterEnabled = spec.filter.enabled

    let maxCutoff = self.sampleRate * 0.45
    let cutoffHz = max(20, min(spec.filter.cutoffHz, maxCutoff))
    if filterEnabled {
      let dt = 1 / self.sampleRate
      let rc = 1 / (2 * Double.pi * cutoffHz)
      lowpassAlpha = dt / (rc + dt)
    } else {
      lowpassAlpha = 1
    }

    self.frequencyHz = max(1, min(frequencyHz, self.sampleRate * 0.49))
    self.amplitude = clampUnit(spec.volume) * clampUnit(velocity)
    self.sustain = clampUnit(spec.envelope.sustain)
    self.attackFrames = frames(for: spec.envelope.attackSeconds)
    self.decayFrames = frames(for: spec.envelope.decaySeconds)
    self.releaseFrames = frames(for: spec.envelope.releaseSeconds)
    self.releaseAfterFrames = frames(for: Double(max(1, durationMs)) / 1000)

    self.phase = 0
    self.filterState = 0
    self.activeFrames = 0
    self.releaseTriggered = false
    self.currentLevel = 0
    self.stageFrameIndex = 0
    self.stageFrameCount = 0
    self.stageStartLevel = 0
    self.stageEndLevel = 0

    beginAttack()
  }

  mutating func reset() {
    stage = .idle
    currentLevel = 0
    amplitude = 0
    filterState = 0
    phase = 0
    activeFrames = 0
    releaseTriggered = false
    stageFrameIndex = 0
    stageFrameCount = 0
  }

  mutating func nextSample() -> Double {
    guard stage != .idle else {
      return 0
    }

    if !releaseTriggered && activeFrames >= releaseAfterFrames {
      beginRelease()
    }
    guard stage != .idle else {
      return 0
    }

    let envelopeLevel = nextEnvelopeLevel()
    let dt = frequencyHz / sampleRate
    let osc: Double
    switch waveform {
    case .square:
      var value = phase < 0.5 ? 1.0 : -1.0
      value += polyBlep(phase, dt)
      var shifted = phase + 0.5
      if shifted >= 1.0 { shifted -= 1.0 }
      value -= polyBlep(shifted, dt)
      osc = value
    case .triangle:
      osc = 1.0 - 4.0 * abs(phase - 0.5)
    case .sawtooth:
      osc = (2.0 * phase - 1.0) - polyBlep(phase, dt)
    case .sine:
      osc = sin(phase * 2.0 * Double.pi)
    }

    phase += dt
    if phase >= 1.0 {
      phase -= floor(phase)
    }

    let dry = osc * envelopeLevel * amplitude
    activeFrames += 1
    if filterEnabled {
      filterState += lowpassAlpha * (dry - filterState)
      return filterState
    }
    return dry
  }

  private func frames(for seconds: Double) -> Int {
    guard seconds > 0 else { return 0 }
    return Int((seconds * sampleRate).rounded())
  }

  private mutating func beginAttack() {
    if attackFrames <= 0 {
      currentLevel = 1
      beginDecay()
      return
    }
    stage = .attack
    stageFrameIndex = 0
    stageFrameCount = attackFrames
    stageStartLevel = 0
    stageEndLevel = 1
  }

  private mutating func beginDecay() {
    if decayFrames <= 0 {
      currentLevel = sustain
      stage = .sustain
      stageFrameIndex = 0
      stageFrameCount = 0
      return
    }
    stage = .decay
    stageFrameIndex = 0
    stageFrameCount = decayFrames
    stageStartLevel = currentLevel
    stageEndLevel = sustain
  }

  private mutating func beginRelease() {
    releaseTriggered = true
    if releaseFrames <= 0 {
      currentLevel = 0
      stage = .idle
      stageFrameIndex = 0
      stageFrameCount = 0
      return
    }
    stage = .release
    stageFrameIndex = 0
    stageFrameCount = releaseFrames
    stageStartLevel = currentLevel
    stageEndLevel = 0
  }

  private mutating func advanceStage() {
    switch stage {
    case .attack:
      beginDecay()
    case .decay:
      stage = .sustain
      stageFrameIndex = 0
      stageFrameCount = 0
    case .release:
      stage = .idle
      currentLevel = 0
      amplitude = 0
      stageFrameIndex = 0
      stageFrameCount = 0
    case .idle, .sustain:
      break
    }
  }

  private mutating func nextEnvelopeLevel() -> Double {
    switch stage {
    case .idle:
      return 0
    case .sustain:
      currentLevel = sustain
      return currentLevel
    case .attack, .decay, .release:
      guard stageFrameCount > 0 else {
        advanceStage()
        return currentLevel
      }
      let progress = Double(stageFrameIndex + 1) / Double(stageFrameCount)
      currentLevel = stageStartLevel + ((stageEndLevel - stageStartLevel) * progress)
      stageFrameIndex += 1
      if stageFrameIndex >= stageFrameCount {
        currentLevel = stageEndLevel
        advanceStage()
      }
      return currentLevel
    }
  }
}

@available(iOS 13.0, *)
private final class AppleSourceSynthState {
  private static let maxVoices = 32

  init(sampleRate: Double, spec: AppleSynthSpec) {
    self.sampleRate = max(1, sampleRate)
    self.spec = spec
    self.voices = Array(repeating: AppleVoice(), count: Self.maxVoices)
  }

  private let lock = NSLock()
  private let sampleRate: Double
  private var spec: AppleSynthSpec
  private var voices: [AppleVoice]
  private var nextBirthOrder: UInt64 = 0

  func update(spec: AppleSynthSpec) {
    lock.lock()
    self.spec = spec
    lock.unlock()
  }

  func triggerNote(frequencyHz: Double, durationMs: Int, velocity: Double) {
    lock.lock()
    var targetIndex = voices.count
    for index in 0..<voices.count {
      if !voices[index].isActive {
        targetIndex = index
        break
      }
    }

    if targetIndex == voices.count {
      var oldestReleasingIndex = voices.count
      var oldestReleasingBirth = UInt64.max
      var oldestAnyIndex = 0
      var oldestAnyBirth = UInt64.max

      for index in 0..<voices.count {
        let birth = voices[index].birthOrder
        if voices[index].isReleasing && birth < oldestReleasingBirth {
          oldestReleasingBirth = birth
          oldestReleasingIndex = index
        }
        if birth < oldestAnyBirth {
          oldestAnyBirth = birth
          oldestAnyIndex = index
        }
      }
      targetIndex = oldestReleasingIndex != voices.count ? oldestReleasingIndex : oldestAnyIndex
    }

    nextBirthOrder &+= 1
    voices[targetIndex].start(
      spec: spec,
      frequencyHz: frequencyHz,
      durationMs: durationMs,
      velocity: velocity,
      sampleRate: sampleRate,
      birthOrder: nextBirthOrder
    )
    lock.unlock()
  }

  func panic() {
    lock.lock()
    for index in 0..<voices.count {
      voices[index].reset()
    }
    lock.unlock()
  }

  func render(frameCount: Int, audioBufferList: UnsafeMutablePointer<AudioBufferList>) -> OSStatus {
    lock.lock()
    defer { lock.unlock() }

    let buffers = UnsafeMutableAudioBufferListPointer(audioBufferList)
    guard !buffers.isEmpty else {
      return 0
    }

    for frame in 0..<frameCount {
      var mixed = 0.0
      for index in 0..<voices.count where voices[index].isActive {
        mixed += voices[index].nextSample()
      }
      let sample = Float(softClip(mixed))
      for buffer in buffers {
        guard let data = buffer.mData else { continue }
        data.assumingMemoryBound(to: Float.self)[frame] = sample
      }
    }

    return 0
  }
}

@available(iOS 13.0, *)
private final class AppleSynthHandle {
  init(
    id: String,
    state: AppleSourceSynthState,
    sourceNode: AVAudioSourceNode
  ) {
    self.id = id
    self.state = state
    self.sourceNode = sourceNode
  }

  let id: String
  let state: AppleSourceSynthState
  let sourceNode: AVAudioSourceNode
  var scheduled: [UUID: DispatchWorkItem] = [:]
}

@available(iOS 13.0, *)
private final class AppleSynthKitEngine {
  private let lock = NSRecursiveLock()
  private let scheduleQueue = DispatchQueue(label: "com.example.synthkit.ios.scheduler", qos: .userInteractive)
  private var audioEngine: AVAudioEngine?
  private var synths: [String: AppleSynthHandle] = [:]
  private var nextSynthId = 1
  private var observers: [NSObjectProtocol] = []

  func initialize(masterVolume: Double) throws {
    lock.lock()
    defer { lock.unlock() }

    if audioEngine == nil {
      let session = AVAudioSession.sharedInstance()
      try session.setCategory(.playback, mode: .default, options: [.mixWithOthers])
      try session.setActive(true)

      let engine = AVAudioEngine()
      engine.mainMixerNode.outputVolume = Float(clampUnit(masterVolume))
      audioEngine = engine
      installObservers(for: engine)
    } else {
      setMasterVolume(masterVolume)
    }
  }

  func disposeEngine() {
    lock.lock()
    defer { lock.unlock() }

    removeObservers()
    panic()
    for synthId in Array(synths.keys) {
      disposeSynth(id: synthId)
    }
    audioEngine?.stop()
    audioEngine?.reset()
    audioEngine = nil
    try? AVAudioSession.sharedInstance().setActive(false, options: [.notifyOthersOnDeactivation])
  }

  func setMasterVolume(_ volume: Double) {
    lock.lock()
    defer { lock.unlock() }
    audioEngine?.mainMixerNode.outputVolume = Float(clampUnit(volume))
  }

  func createSynth(spec: AppleSynthSpec) throws -> String {
    lock.lock()
    defer { lock.unlock() }

    try ensureInitialized()
    let synthId = "ios_synth_\(nextSynthId)"
    nextSynthId += 1
    synths[synthId] = try makeSynthHandle(id: synthId, spec: spec)
    return synthId
  }

  func updateSynth(id: String, spec: AppleSynthSpec) throws {
    lock.lock()
    defer { lock.unlock() }

    try ensureInitialized()
    guard let handle = synths[id] else {
      throw SynthKitError.unknownSynth(id)
    }
    handle.state.update(spec: spec)
  }

  func triggerNote(
    synthId: String,
    frequencyHz: Double,
    durationMs: Int,
    velocity: Double,
    delayMs: Int
  ) throws {
    guard frequencyHz.isFinite && frequencyHz > 0 else {
      throw SynthKitError.invalidArguments("Frequency must be greater than zero.")
    }
    guard durationMs >= 0 else {
      throw SynthKitError.invalidArguments("Duration cannot be negative.")
    }
    guard delayMs >= 0 else {
      throw SynthKitError.invalidArguments("Delay cannot be negative.")
    }

    lock.lock()
    defer { lock.unlock() }

    guard let handle = synths[synthId] else {
      throw SynthKitError.unknownSynth(synthId)
    }
    if delayMs <= 0 {
      handle.state.triggerNote(
        frequencyHz: frequencyHz,
        durationMs: durationMs,
        velocity: velocity
      )
      return
    }
    schedule(
      on: handle,
      afterMs: delayMs,
      frequencyHz: frequencyHz,
      durationMs: durationMs,
      velocity: velocity
    )
  }

  func cancelScheduledNotes(synthId: String?) {
    lock.lock()
    defer { lock.unlock() }

    if let synthId, let handle = synths[synthId] {
      cancel(handle: handle)
      return
    }
    for handle in synths.values {
      cancel(handle: handle)
    }
  }

  func panic() {
    lock.lock()
    defer { lock.unlock() }

    cancelScheduledNotes(synthId: nil)
    for handle in synths.values {
      handle.state.panic()
    }
  }

  func disposeSynth(id: String) {
    lock.lock()
    defer { lock.unlock() }

    guard let handle = synths.removeValue(forKey: id) else {
      return
    }
    cancel(handle: handle)
    handle.state.panic()
    detach(handle: handle)
  }

  private func installObservers(for engine: AVAudioEngine) {
    let center = NotificationCenter.default
    let interruptionObserver = center.addObserver(
      forName: AVAudioSession.interruptionNotification,
      object: AVAudioSession.sharedInstance(),
      queue: nil
    ) { [weak self] notification in
      self?.handleInterruption(notification)
    }
    let configObserver = center.addObserver(
      forName: .AVAudioEngineConfigurationChange,
      object: engine,
      queue: nil
    ) { [weak self] _ in
      self?.restartEngineIfNeeded()
    }
    observers = [interruptionObserver, configObserver]
  }

  private func removeObservers() {
    let center = NotificationCenter.default
    for observer in observers {
      center.removeObserver(observer)
    }
    observers.removeAll()
  }

  private func handleInterruption(_ notification: Notification) {
    guard
      let userInfo = notification.userInfo,
      let rawType = userInfo[AVAudioSessionInterruptionTypeKey] as? UInt,
      let type = AVAudioSession.InterruptionType(rawValue: rawType)
    else {
      return
    }
    if type == .ended {
      try? AVAudioSession.sharedInstance().setActive(true)
      restartEngineIfNeeded()
    }
  }

  private func restartEngineIfNeeded() {
    lock.lock()
    defer { lock.unlock() }

    guard let engine = audioEngine, !synths.isEmpty, !engine.isRunning else {
      return
    }
    engine.prepare()
    try? engine.start()
  }

  private func ensureInitialized() throws {
    if audioEngine == nil {
      throw SynthKitError.invalidArguments("Call initialize() before using the plugin.")
    }
  }

  private func makeSynthHandle(id: String, spec: AppleSynthSpec) throws -> AppleSynthHandle {
    guard let engine = audioEngine else {
      throw SynthKitError.invalidArguments("Audio engine is not ready.")
    }

    let sampleRate = resolveSampleRate(for: engine)
    let channelCount = resolveChannelCount(for: engine)
    guard let format = AVAudioFormat(
      standardFormatWithSampleRate: sampleRate,
      channels: channelCount
    ) else {
      throw SynthKitError.engineFailure("Unable to configure the Apple audio format.")
    }

    let state = AppleSourceSynthState(sampleRate: sampleRate, spec: spec)
    let sourceNode = AVAudioSourceNode { _, _, frameCount, audioBufferList -> OSStatus in
      state.render(frameCount: Int(frameCount), audioBufferList: audioBufferList)
    }

    engine.attach(sourceNode)
    engine.connect(sourceNode, to: engine.mainMixerNode, format: format)

    do {
      if !engine.isRunning {
        engine.prepare()
        try engine.start()
      }
    } catch {
      engine.disconnectNodeOutput(sourceNode)
      engine.detach(sourceNode)
      throw SynthKitError.engineFailure(
        "Failed to start the Apple audio engine: \(error.localizedDescription)"
      )
    }

    return AppleSynthHandle(id: id, state: state, sourceNode: sourceNode)
  }

  private func schedule(
    on handle: AppleSynthHandle,
    afterMs delayMs: Int,
    frequencyHz: Double,
    durationMs: Int,
    velocity: Double
  ) {
    let workId = UUID()
    let synthId = handle.id
    let workItem = DispatchWorkItem { [weak self] in
      guard let self else { return }
      self.lock.lock()
      defer { self.lock.unlock() }
      guard let activeHandle = self.synths[synthId], activeHandle === handle else {
        return
      }
      activeHandle.scheduled.removeValue(forKey: workId)
      activeHandle.state.triggerNote(
        frequencyHz: frequencyHz,
        durationMs: durationMs,
        velocity: velocity
      )
    }
    handle.scheduled[workId] = workItem
    scheduleQueue.asyncAfter(deadline: .now() + .milliseconds(delayMs), execute: workItem)
  }

  private func cancel(handle: AppleSynthHandle) {
    for workItem in handle.scheduled.values {
      workItem.cancel()
    }
    handle.scheduled.removeAll()
  }

  private func detach(handle: AppleSynthHandle) {
    guard let engine = audioEngine else {
      return
    }
    engine.disconnectNodeOutput(handle.sourceNode)
    engine.detach(handle.sourceNode)
  }

  private func resolveSampleRate(for engine: AVAudioEngine) -> Double {
    let outputSampleRate = engine.outputNode.inputFormat(forBus: 0).sampleRate
    if outputSampleRate > 0 {
      return outputSampleRate
    }
    let mixerSampleRate = engine.mainMixerNode.outputFormat(forBus: 0).sampleRate
    if mixerSampleRate > 0 {
      return mixerSampleRate
    }
    return 44_100
  }

  private func resolveChannelCount(for engine: AVAudioEngine) -> AVAudioChannelCount {
    let mixerChannels = engine.mainMixerNode.outputFormat(forBus: 0).channelCount
    if mixerChannels > 0 {
      return mixerChannels
    }
    let outputChannels = engine.outputNode.inputFormat(forBus: 0).channelCount
    if outputChannels > 0 {
      return outputChannels
    }
    return 2
  }
}

@available(iOS 13.0, *)
private final class AppleFfiBridge {
  private let lock = NSLock()
  private let engine = AppleSynthKitEngine()
  private var synthIds: [Int32: String] = [:]
  private var nextHandle: Int32 = 1

  func initialize(masterVolume: Double) throws {
    try engine.initialize(masterVolume: masterVolume)
  }

  func disposeEngine() {
    engine.disposeEngine()
    lock.lock()
    synthIds.removeAll()
    lock.unlock()
  }

  func setMasterVolume(_ volume: Double) {
    engine.setMasterVolume(volume)
  }

  func createSynth(spec: AppleSynthSpec) throws -> Int32 {
    let synthId = try engine.createSynth(spec: spec)
    lock.lock()
    defer { lock.unlock() }
    let handle = nextHandle
    nextHandle += 1
    synthIds[handle] = synthId
    return handle
  }

  func updateSynth(handle: Int32, spec: AppleSynthSpec) throws {
    try engine.updateSynth(id: try requireSynthId(handle), spec: spec)
  }

  func triggerNote(
    handle: Int32,
    frequencyHz: Double,
    durationMs: Int,
    velocity: Double,
    delayMs: Int
  ) throws {
    try engine.triggerNote(
      synthId: try requireSynthId(handle),
      frequencyHz: frequencyHz,
      durationMs: durationMs,
      velocity: velocity,
      delayMs: delayMs
    )
  }

  func cancelScheduledNotes(handle: Int32) throws {
    if handle < 0 {
      engine.cancelScheduledNotes(synthId: nil)
      return
    }
    engine.cancelScheduledNotes(synthId: try requireSynthId(handle))
  }

  func panic() {
    engine.panic()
  }

  func disposeSynth(handle: Int32) throws {
    let synthId = try requireSynthId(handle)
    engine.disposeSynth(id: synthId)
    lock.lock()
    synthIds.removeValue(forKey: handle)
    lock.unlock()
  }

  private func requireSynthId(_ handle: Int32) throws -> String {
    lock.lock()
    defer { lock.unlock() }
    guard let synthId = synthIds[handle] else {
      throw SynthKitError.unknownSynth("ffi_handle_\(handle)")
    }
    return synthId
  }
}

@available(iOS 13.0, *)
private enum AppleFfiBridgeHolder {
  static let shared = AppleFfiBridge()
}

private let appleFfiErrorLock = NSLock()
private var appleFfiLastErrorStorage: UnsafeMutablePointer<CChar>?

private func setAppleFfiLastError(_ message: String) {
  appleFfiErrorLock.lock()
  if let storage = appleFfiLastErrorStorage {
    free(storage)
  }
  appleFfiLastErrorStorage = strdup(message)
  appleFfiErrorLock.unlock()
}

private func clearAppleFfiLastError() {
  setAppleFfiLastError("")
}

private func withAppleFfiResult(_ body: () throws -> Int32) -> Int32 {
  do {
    let result = try body()
    clearAppleFfiLastError()
    return result
  } catch {
    setAppleFfiLastError(error.localizedDescription)
    return 0
  }
}

private func appleFfiSpec(
  waveform: Int32,
  volume: Double,
  attackMs: Int32,
  decayMs: Int32,
  sustain: Double,
  releaseMs: Int32,
  filterEnabled: Int32,
  cutoffHz: Double
) -> AppleSynthSpec {
  AppleSynthSpec(
    waveform: AppleWaveform(ffiCode: waveform),
    volume: volume,
    envelope: AppleEnvelopeSpec(
      attackSeconds: Double(max(0, attackMs)) / 1000,
      decaySeconds: Double(max(0, decayMs)) / 1000,
      sustain: sustain,
      releaseSeconds: Double(max(0, releaseMs)) / 1000
    ),
    filter: AppleFilterSpec(
      enabled: filterEnabled != 0,
      cutoffHz: cutoffHz
    )
  )
}

@_cdecl("synthkit_ffi_is_supported")
public func synthkit_ffi_is_supported() -> Int32 {
  if #available(iOS 13.0, *) {
    return 1
  }
  return 0
}

@_cdecl("synthkit_ffi_get_backend_name")
public func synthkit_ffi_get_backend_name() -> Int32 {
  setAppleFfiLastError("ffi-ios")
  return 1
}

@_cdecl("synthkit_ffi_last_error_message")
public func synthkit_ffi_last_error_message() -> UnsafePointer<CChar>? {
  appleFfiErrorLock.lock()
  defer { appleFfiErrorLock.unlock() }
  return UnsafePointer(appleFfiLastErrorStorage)
}

@_cdecl("synthkit_ffi_initialize")
public func synthkit_ffi_initialize(_ masterVolume: Double) -> Int32 {
  withAppleFfiResult {
    guard #available(iOS 13.0, *) else {
      throw SynthKitError.engineFailure("FFI backend is unavailable on this iOS version.")
    }
    try AppleFfiBridgeHolder.shared.initialize(masterVolume: masterVolume)
    return 1
  }
}

@_cdecl("synthkit_ffi_dispose_engine")
public func synthkit_ffi_dispose_engine() {
  if #available(iOS 13.0, *) {
    AppleFfiBridgeHolder.shared.disposeEngine()
  }
}

@_cdecl("synthkit_ffi_set_master_volume")
public func synthkit_ffi_set_master_volume(_ volume: Double) -> Int32 {
  withAppleFfiResult {
    guard #available(iOS 13.0, *) else {
      throw SynthKitError.engineFailure("FFI backend is unavailable on this iOS version.")
    }
    AppleFfiBridgeHolder.shared.setMasterVolume(volume)
    return 1
  }
}

@_cdecl("synthkit_ffi_create_synth")
public func synthkit_ffi_create_synth(
  _ waveform: Int32,
  _ volume: Double,
  _ attackMs: Int32,
  _ decayMs: Int32,
  _ sustain: Double,
  _ releaseMs: Int32,
  _ filterEnabled: Int32,
  _ cutoffHz: Double
) -> Int32 {
  withAppleFfiResult {
    guard #available(iOS 13.0, *) else {
      throw SynthKitError.engineFailure("FFI backend is unavailable on this iOS version.")
    }
    return try AppleFfiBridgeHolder.shared.createSynth(
      spec: appleFfiSpec(
        waveform: waveform,
        volume: volume,
        attackMs: attackMs,
        decayMs: decayMs,
        sustain: sustain,
        releaseMs: releaseMs,
        filterEnabled: filterEnabled,
        cutoffHz: cutoffHz
      )
    )
  }
}

@_cdecl("synthkit_ffi_update_synth")
public func synthkit_ffi_update_synth(
  _ synthHandle: Int32,
  _ waveform: Int32,
  _ volume: Double,
  _ attackMs: Int32,
  _ decayMs: Int32,
  _ sustain: Double,
  _ releaseMs: Int32,
  _ filterEnabled: Int32,
  _ cutoffHz: Double
) -> Int32 {
  withAppleFfiResult {
    guard #available(iOS 13.0, *) else {
      throw SynthKitError.engineFailure("FFI backend is unavailable on this iOS version.")
    }
    try AppleFfiBridgeHolder.shared.updateSynth(
      handle: synthHandle,
      spec: appleFfiSpec(
        waveform: waveform,
        volume: volume,
        attackMs: attackMs,
        decayMs: decayMs,
        sustain: sustain,
        releaseMs: releaseMs,
        filterEnabled: filterEnabled,
        cutoffHz: cutoffHz
      )
    )
    return 1
  }
}

@_cdecl("synthkit_ffi_trigger_note")
public func synthkit_ffi_trigger_note(
  _ synthHandle: Int32,
  _ frequencyHz: Double,
  _ durationMs: Int32,
  _ velocity: Double,
  _ delayMs: Int32
) -> Int32 {
  withAppleFfiResult {
    guard #available(iOS 13.0, *) else {
      throw SynthKitError.engineFailure("FFI backend is unavailable on this iOS version.")
    }
    try AppleFfiBridgeHolder.shared.triggerNote(
      handle: synthHandle,
      frequencyHz: frequencyHz,
      durationMs: Int(durationMs),
      velocity: velocity,
      delayMs: Int(delayMs)
    )
    return 1
  }
}

@_cdecl("synthkit_ffi_cancel_scheduled_notes")
public func synthkit_ffi_cancel_scheduled_notes(_ synthHandle: Int32) -> Int32 {
  withAppleFfiResult {
    guard #available(iOS 13.0, *) else {
      throw SynthKitError.engineFailure("FFI backend is unavailable on this iOS version.")
    }
    try AppleFfiBridgeHolder.shared.cancelScheduledNotes(handle: synthHandle)
    return 1
  }
}

@_cdecl("synthkit_ffi_panic")
public func synthkit_ffi_panic() -> Int32 {
  withAppleFfiResult {
    guard #available(iOS 13.0, *) else {
      throw SynthKitError.engineFailure("FFI backend is unavailable on this iOS version.")
    }
    AppleFfiBridgeHolder.shared.panic()
    return 1
  }
}

@_cdecl("synthkit_ffi_dispose_synth")
public func synthkit_ffi_dispose_synth(_ synthHandle: Int32) -> Int32 {
  withAppleFfiResult {
    guard #available(iOS 13.0, *) else {
      throw SynthKitError.engineFailure("FFI backend is unavailable on this iOS version.")
    }
    try AppleFfiBridgeHolder.shared.disposeSynth(handle: synthHandle)
    return 1
  }
}
