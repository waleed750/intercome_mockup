import 'package:flutter/services.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:intercom_core/src/daemon/intercomd_video.dart';

void main() {
  TestWidgetsFlutterBinding.ensureInitialized();
  const channel = MethodChannel('syncn/video');

  test('the last picture stays after stop and goes with forget', () async {
    Object? forgetReply;
    TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
        .setMockMethodCallHandler(channel, (call) async {
      return switch (call.method) {
        'start' => {'textureId': 7},
        'forget' => forgetReply,
        _ => null,
      };
    });
    final video = IntercomdVideo();

    await video.start();
    await video.stop();
    expect(video.textureId, 7);

    // A new video runs but sent no picture yet: a clean texture replaces it.
    forgetReply = {'textureId': 8};
    await video.forget();
    expect(video.textureId, 8);

    forgetReply = null;
    await video.forget();
    expect(video.textureId, isNull);
  });
}
