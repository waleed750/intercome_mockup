import 'package:flutter_test/flutter_test.dart';
import 'package:intercom_core/intercom_core.dart';

void main() {
  group('IntercomdState.answeredRemotely', () {
    test('parses remote answer ownership', () {
      final state = IntercomdState.fromJson({
        'event': 'state',
        'state': 'connected',
        'answered_by': 'remote',
      });

      expect(state.answeredRemotely, isTrue);
    });

    test('is false when answered by panel or when ownership is missing', () {
      final panel = IntercomdState.fromJson({
        'event': 'state',
        'state': 'connected',
        'answered_by': 'panel',
      });
      final missing = IntercomdState.fromJson({
        'event': 'state',
        'state': 'ringing',
      });

      expect(panel.answeredRemotely, isFalse);
      expect(missing.answeredRemotely, isFalse);
    });

    test('offline copy resets remote answer ownership', () {
      const state = IntercomdState(
        phase: IntercomdPhase.connected,
        answeredRemotely: true,
      );

      expect(state.copyWith(offline: true).answeredRemotely, isFalse);
    });
  });
}
