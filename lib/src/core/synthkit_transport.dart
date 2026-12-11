import '../../synthkit_platform_interface.dart';
import '../models/synthkit_note.dart';
import '../support/synthkit_clock.dart';
import 'synthkit_synth.dart';

class SynthKitTransport {
  SynthKitTransport();

  late SynthKitClock _clock;
  bool _attached = false;
  bool _running = false;
  Duration? _segmentStartedAt;
  double _accumulatedBeats = 0;
  double _bpm = 120;

  final List<_ScheduledNote> _sequence = <_ScheduledNote>[];

  double get bpm => _bpm;
  bool get isRunning => _running;

  void attach({required SynthKitClock clock, required double bpm}) {
    if (_attached) {
      return;
    }
    if (!bpm.isFinite || bpm <= 0) {
      throw ArgumentError.value(bpm, 'bpm', 'BPM must be greater than zero.');
    }
    _clock = clock;
    _bpm = bpm;
    _attached = true;
  }

  Future<void> setBpm(double bpm) async {
    _ensureAttached();
    if (!bpm.isFinite || bpm <= 0) {
      throw ArgumentError.value(bpm, 'bpm', 'BPM must be greater than zero.');
    }
    if (_running) {
      _accumulatedBeats = _elapsedBeats;
      _segmentStartedAt = _clock.now();
    }
    _bpm = bpm;
    if (_running) {
      await SynthKitPlatform.instance.cancelScheduledNotes();
      await _scheduleFromBeat(_accumulatedBeats);
    }
  }

  Future<void> start() async {
    _ensureAttached();
    if (_running) {
      return;
    }
    _running = true;
    _accumulatedBeats = 0;
    _segmentStartedAt = _clock.now();
    await SynthKitPlatform.instance.cancelScheduledNotes();
    await _scheduleFromBeat(0);
  }

  Future<void> stop({bool clearSequence = false}) async {
    if (!_attached) {
      return;
    }
    _running = false;
    _accumulatedBeats = 0;
    _segmentStartedAt = null;
    await SynthKitPlatform.instance.cancelScheduledNotes();
    await SynthKitPlatform.instance.panic();
    if (clearSequence) {
      _sequence.clear();
    }
  }

  Future<void> clear() async {
    _sequence.clear();
    await SynthKitPlatform.instance.cancelScheduledNotes();
  }

  Future<void> unscheduleSynth(SynthKitSynth synth) async {
    removeSynthFromSequence(synth);
    await SynthKitPlatform.instance.cancelScheduledNotes(synthId: synth.id);
  }

  void removeSynthFromSequence(SynthKitSynth synth) {
    _sequence.removeWhere((event) => event.synth == synth);
  }

  Future<void> schedule({
    required SynthKitSynth synth,
    required SynthKitNote note,
    required double beat,
    double durationBeats = 1,
    double velocity = 1,
  }) async {
    _ensureAttached();
    if (synth.isDisposed) {
      throw StateError('SynthKitSynth ${synth.id} has already been disposed.');
    }
    if (!beat.isFinite || beat < 0) {
      throw ArgumentError.value(beat, 'beat', 'Beat cannot be negative.');
    }
    if (!durationBeats.isFinite || durationBeats <= 0) {
      throw ArgumentError.value(
        durationBeats,
        'durationBeats',
        'Duration must be greater than zero.',
      );
    }

    final scheduledNote = _ScheduledNote(
      synth: synth,
      note: note,
      beat: beat,
      durationBeats: durationBeats,
      velocity: velocity.clamp(0.0, 1.0).toDouble(),
    );
    _sequence.add(scheduledNote);
    _sequence.sort((left, right) => left.beat.compareTo(right.beat));

    if (_running) {
      final elapsedBeats = _elapsedBeats;
      final beatOffset = beat - elapsedBeats;
      final delay = beatOffset <= 0
          ? Duration.zero
          : _beatsToDuration(beatOffset);
      await synth.triggerAttackRelease(
        note,
        _beatsToDuration(durationBeats),
        velocity: scheduledNote.velocity,
        delay: delay,
      );
    }
  }

  Future<void> _scheduleFromBeat(double elapsedBeats) async {
    _sequence.removeWhere((event) => event.synth.isDisposed);
    for (final note in _sequence) {
      final beatOffset = note.beat - elapsedBeats;
      if (beatOffset < 0) {
        continue;
      }
      await note.synth.triggerAttackRelease(
        note.note,
        _beatsToDuration(note.durationBeats),
        velocity: note.velocity,
        delay: beatOffset == 0 ? Duration.zero : _beatsToDuration(beatOffset),
      );
    }
  }

  Duration _beatsToDuration(double beats) {
    final microsecondsPerBeat = (Duration.microsecondsPerSecond * 60) / _bpm;
    return Duration(microseconds: (beats * microsecondsPerBeat).round());
  }

  double get _elapsedBeats {
    final segmentStartedAt = _segmentStartedAt;
    if (!_running || segmentStartedAt == null) {
      return 0;
    }
    final elapsed = _clock.now() - segmentStartedAt;
    return _accumulatedBeats +
        (elapsed.inMicroseconds / (Duration.microsecondsPerSecond * 60) * _bpm);
  }

  void _ensureAttached() {
    if (!_attached) {
      throw StateError('SynthKitTransport is not attached to an engine yet.');
    }
  }
}

class _ScheduledNote {
  const _ScheduledNote({
    required this.synth,
    required this.note,
    required this.beat,
    required this.durationBeats,
    required this.velocity,
  });

  final SynthKitSynth synth;
  final SynthKitNote note;
  final double beat;
  final double durationBeats;
  final double velocity;
}
