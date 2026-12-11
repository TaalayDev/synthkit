import 'package:flutter_test/flutter_test.dart';
import 'package:plugin_platform_interface/plugin_platform_interface.dart';
import 'package:synthkit/src/support/synthkit_clock.dart';
import 'package:synthkit/synthkit.dart';
import 'package:synthkit/synthkit_method_channel.dart';
import 'package:synthkit/synthkit_platform_interface.dart';

class FakeSynthKitPlatform
    with MockPlatformInterfaceMixin
    implements SynthKitPlatform {
  bool initialized = false;
  int initializeCalls = 0;
  int disposeEngineCalls = 0;
  int panicCalls = 0;
  final List<String?> cancelCalls = <String?>[];
  final List<String> disposedSynths = <String>[];
  final Map<String, SynthKitSynthOptions> updatedSynths =
      <String, SynthKitSynthOptions>{};
  final List<TriggeredNote> triggeredNotes = <TriggeredNote>[];
  double masterVolume = 0.8;
  int synthCount = 0;

  @override
  Future<void> cancelScheduledNotes({String? synthId}) async {
    cancelCalls.add(synthId);
  }

  @override
  Future<String> createSynth(SynthKitSynthOptions options) async {
    synthCount += 1;
    return 'fake_synth_$synthCount';
  }

  @override
  Future<void> disposeEngine() async {
    initialized = false;
    disposeEngineCalls += 1;
  }

  @override
  Future<void> disposeSynth(String synthId) async {
    disposedSynths.add(synthId);
  }

  @override
  Future<String> getBackendName() async => 'fake-backend';

  @override
  Future<void> initialize({
    required double masterVolume,
    String? toneJsUrl,
  }) async {
    initialized = true;
    initializeCalls += 1;
    this.masterVolume = masterVolume;
  }

  @override
  Future<void> panic() async {
    panicCalls += 1;
  }

  @override
  Future<void> setMasterVolume(double volume) async {
    masterVolume = volume;
  }

  @override
  Future<void> triggerNote({
    required String synthId,
    required double frequencyHz,
    required Duration duration,
    required double velocity,
    Duration delay = Duration.zero,
  }) async {
    triggeredNotes.add(
      TriggeredNote(
        synthId: synthId,
        frequencyHz: frequencyHz,
        duration: duration,
        velocity: velocity,
        delay: delay,
      ),
    );
  }

  @override
  Future<void> updateSynth(
    String synthId,
    SynthKitSynthOptions options,
  ) async {
    updatedSynths[synthId] = options;
  }
}

class TriggeredNote {
  const TriggeredNote({
    required this.synthId,
    required this.frequencyHz,
    required this.duration,
    required this.velocity,
    required this.delay,
  });

  final String synthId;
  final double frequencyHz;
  final Duration duration;
  final double velocity;
  final Duration delay;
}

class FakeClock implements SynthKitClock {
  Duration current = Duration.zero;

  @override
  Duration now() => current;
}

void main() {
  final SynthKitPlatform initialPlatform = SynthKitPlatform.instance;

  tearDown(() {
    SynthKitPlatform.instance = initialPlatform;
  });

  test('$MethodChannelSynthKit is the default instance', () {
    expect(initialPlatform, isA<MethodChannelSynthKit>());
  });

  group('SynthKitNote', () {
    test('parse resolves note names to expected midi and frequency', () {
      final note = SynthKitNote.parse('A4');

      expect(note.midi, 69);
      expect(note.label, 'A4');
      expect(note.frequencyHz, closeTo(440.0, 0.001));
    });

    test('parse accepts flat notes even if fully uppercased', () {
      final flatNote = SynthKitNote.parse('Bb5');
      final uppercasedFlatNote = SynthKitNote.parse('BB5');

      expect(uppercasedFlatNote.midi, flatNote.midi);
      expect(
        uppercasedFlatNote.frequencyHz,
        closeTo(flatNote.frequencyHz, 0.001),
      );
    });

    test('parse supports negative octaves and MIDI bounds', () {
      final lowest = SynthKitNote.parse('C-1');
      final highest = SynthKitNote.midi(127);

      expect(lowest.midi, 0);
      expect(highest.label, 'G9');
      expect(() => SynthKitNote.midi(-1), throwsArgumentError);
      expect(() => SynthKitNote.midi(128), throwsArgumentError);
      expect(() => SynthKitNote.parse('H4'), throwsFormatException);
      expect(() => SynthKitNote.frequency(0), throwsArgumentError);
      expect(() => SynthKitNote.frequency(-440), throwsArgumentError);
    });
  });

  group('SynthKitEngine & SynthKitSynth lifecycle', () {
    test('enforces initialization, clamps volume, and disposes cleanly', () async {
      final fakePlatform = FakeSynthKitPlatform();
      SynthKitPlatform.instance = fakePlatform;

      final engine = SynthKitEngine();
      await expectLater(engine.createSynth(), throwsStateError);
      await expectLater(engine.initialize(bpm: 0), throwsArgumentError);

      await engine.initialize(bpm: 120, masterVolume: 1.5);
      await engine.initialize(bpm: 90, masterVolume: 0.2);

      expect(fakePlatform.initializeCalls, 1);
      expect(engine.masterVolume, 1.0);

      await engine.setMasterVolume(-0.3);
      expect(engine.masterVolume, 0.0);
      expect(fakePlatform.masterVolume, 0.0);

      final synth = await engine.createSynth();
      const updated = SynthKitSynthOptions(
        waveform: SynthKitWaveform.sawtooth,
        volume: 0.6,
      );
      await synth.update(updated);
      expect(fakePlatform.updatedSynths[synth.id], updated);

      await synth.triggerAttackRelease(
        SynthKitNote.parse('C4'),
        const Duration(milliseconds: 100),
        velocity: 2.0,
      );
      expect(fakePlatform.triggeredNotes.single.velocity, 1.0);

      await expectLater(
        synth.triggerAttackRelease(
          SynthKitNote.parse('C4'),
          const Duration(milliseconds: -10),
        ),
        throwsArgumentError,
      );
      await expectLater(
        synth.triggerAttackRelease(
          SynthKitNote.parse('C4'),
          const Duration(milliseconds: 100),
          delay: const Duration(milliseconds: -1),
        ),
        throwsArgumentError,
      );

      await engine.dispose();
      await engine.dispose(); // idempotent

      expect(synth.isDisposed, isTrue);
      expect(fakePlatform.disposeEngineCalls, 1);
      expect(fakePlatform.disposedSynths, contains(synth.id));
      await expectLater(engine.createSynth(), throwsStateError);
    });
  });

  group('SynthKitTransport', () {
    test('schedules notes in beat time', () async {
      final fakePlatform = FakeSynthKitPlatform();
      final fakeClock = FakeClock();
      SynthKitPlatform.instance = fakePlatform;

      final engine = SynthKitEngine(clock: fakeClock);
      await engine.initialize(bpm: 120, masterVolume: 0.5);
      final synth = await engine.createSynth();

      await engine.transport.schedule(
        synth: synth,
        note: SynthKitNote.parse('C4'),
        beat: 2,
        durationBeats: 1,
        velocity: 0.9,
      );
      await engine.transport.start();

      expect(fakePlatform.initialized, isTrue);
      expect(fakePlatform.triggeredNotes, hasLength(1));
      expect(
        fakePlatform.triggeredNotes.single.delay,
        const Duration(seconds: 1),
      );
      expect(
        fakePlatform.triggeredNotes.single.duration,
        const Duration(milliseconds: 500),
      );
      expect(fakePlatform.triggeredNotes.single.velocity, closeTo(0.9, 0.001));

      await engine.dispose();
    });

    test('preserves elapsed beat position across multiple setBpm calls', () async {
      final fakePlatform = FakeSynthKitPlatform();
      final fakeClock = FakeClock();
      SynthKitPlatform.instance = fakePlatform;

      final engine = SynthKitEngine(clock: fakeClock);
      await engine.initialize(bpm: 120); // 2 beats/sec
      final synth = await engine.createSynth();

      await engine.transport.schedule(
        synth: synth,
        note: SynthKitNote.parse('C4'),
        beat: 4,
        durationBeats: 1,
      );
      await engine.transport.start();
      fakePlatform.triggeredNotes.clear();

      // Advance 1s at 120 BPM => 2 beats elapsed. Switch to 60 BPM (1 beat/sec).
      fakeClock.current = const Duration(seconds: 1);
      await engine.transport.setBpm(60);
      expect(fakePlatform.triggeredNotes, hasLength(1));
      // Remaining 2 beats at 60 BPM => 2s delay.
      expect(
        fakePlatform.triggeredNotes.single.delay,
        const Duration(seconds: 2),
      );

      fakePlatform.triggeredNotes.clear();

      // Advance another 1s at 60 BPM => 3 beats total elapsed. Switch to 120 BPM.
      fakeClock.current = const Duration(seconds: 2);
      await engine.transport.setBpm(120);
      expect(fakePlatform.triggeredNotes, hasLength(1));
      // Remaining 1 beat at 120 BPM => 500ms delay (no playhead jump!).
      expect(
        fakePlatform.triggeredNotes.single.delay,
        const Duration(milliseconds: 500),
      );

      await engine.dispose();
    });

    test('prunes disposed synth from sequence and rejects scheduling it', () async {
      final fakePlatform = FakeSynthKitPlatform();
      final fakeClock = FakeClock();
      SynthKitPlatform.instance = fakePlatform;

      final engine = SynthKitEngine(clock: fakeClock);
      await engine.initialize(bpm: 120);
      final synthA = await engine.createSynth();
      final synthB = await engine.createSynth();

      await engine.transport.schedule(
        synth: synthA,
        note: SynthKitNote.parse('C4'),
        beat: 0,
      );
      await engine.transport.schedule(
        synth: synthB,
        note: SynthKitNote.parse('E4'),
        beat: 1,
      );

      await synthA.dispose();
      await expectLater(
        engine.transport.schedule(
          synth: synthA,
          note: SynthKitNote.parse('G4'),
          beat: 2,
        ),
        throwsStateError,
      );

      await engine.transport.start();
      expect(fakePlatform.triggeredNotes, hasLength(1));
      expect(fakePlatform.triggeredNotes.single.synthId, synthB.id);

      await engine.transport.stop(clearSequence: true);
      expect(engine.transport.isRunning, isFalse);
      expect(fakePlatform.panicCalls, 1);

      await engine.dispose();
    });

    test('validates schedule and setBpm arguments', () async {
      final fakePlatform = FakeSynthKitPlatform();
      SynthKitPlatform.instance = fakePlatform;

      final engine = SynthKitEngine();
      await engine.initialize(bpm: 120);
      final synth = await engine.createSynth();

      await expectLater(engine.transport.setBpm(0), throwsArgumentError);
      await expectLater(engine.transport.setBpm(-60), throwsArgumentError);
      await expectLater(
        engine.transport.schedule(
          synth: synth,
          note: SynthKitNote.parse('A4'),
          beat: -1,
        ),
        throwsArgumentError,
      );
      await expectLater(
        engine.transport.schedule(
          synth: synth,
          note: SynthKitNote.parse('A4'),
          beat: 0,
          durationBeats: 0,
        ),
        throwsArgumentError,
      );

      await engine.dispose();
    });
  });
}
