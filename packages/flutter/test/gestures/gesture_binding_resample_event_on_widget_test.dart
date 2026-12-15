// Copyright 2014 The Flutter Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

import 'dart:ui' as ui;

import 'package:flutter/gestures.dart';
import 'package:flutter/scheduler.dart';
import 'package:flutter/widgets.dart';
import 'package:flutter_test/flutter_test.dart';

void main() {
  testWidgets('PointerEvent resampling on a widget', (WidgetTester tester) async {
    Duration currentTestFrameTime() => Duration(
      milliseconds: TestWidgetsFlutterBinding.instance.clock.now().millisecondsSinceEpoch,
    );
    void requestFrame() => SchedulerBinding.instance.scheduleFrameCallback((_) {});
    final Duration epoch = currentTestFrameTime();
    final packet = ui.PointerDataPacket(
      data: <ui.PointerData>[
        ui.PointerData(viewId: tester.view.viewId, change: ui.PointerChange.add, timeStamp: epoch),
        ui.PointerData(viewId: tester.view.viewId, change: ui.PointerChange.down, timeStamp: epoch),
        ui.PointerData(
          viewId: tester.view.viewId,
          change: ui.PointerChange.move,
          physicalX: 15.0,
          timeStamp: epoch + const Duration(milliseconds: 10),
        ),
        ui.PointerData(
          viewId: tester.view.viewId,
          change: ui.PointerChange.move,
          physicalX: 30.0,
          timeStamp: epoch + const Duration(milliseconds: 20),
        ),
        ui.PointerData(
          viewId: tester.view.viewId,
          change: ui.PointerChange.move,
          physicalX: 45.0,
          timeStamp: epoch + const Duration(milliseconds: 30),
        ),
        ui.PointerData(
          viewId: tester.view.viewId,
          change: ui.PointerChange.move,
          physicalX: 50.0,
          timeStamp: epoch + const Duration(milliseconds: 40),
        ),
        ui.PointerData(
          viewId: tester.view.viewId,
          change: ui.PointerChange.up,
          physicalX: 60.0,
          timeStamp: epoch + const Duration(milliseconds: 40),
        ),
        ui.PointerData(
          viewId: tester.view.viewId,
          change: ui.PointerChange.remove,
          physicalX: 60.0,
          timeStamp: epoch + const Duration(milliseconds: 40),
        ),
      ],
    );

    final events = <PointerEvent>[];
    await tester.pumpWidget(
      Directionality(
        textDirection: TextDirection.ltr,
        child: Listener(
          onPointerDown: (PointerDownEvent event) => events.add(event),
          onPointerMove: (PointerMoveEvent event) => events.add(event),
          onPointerUp: (PointerUpEvent event) => events.add(event),
          child: const Text('test'),
        ),
      ),
    );

    GestureBinding.instance.resamplingEnabled = true;
    const kSamplingOffset = Duration(milliseconds: -5);
    GestureBinding.instance.samplingOffset = kSamplingOffset;
    GestureBinding.instance.platformDispatcher.onPointerDataPacket!(packet);
    expect(events.length, 0);

    requestFrame();
    await tester.pump(const Duration(milliseconds: 10));
    expect(events.length, 1);
    expect(events[0], isA<PointerDownEvent>());
    expect(events[0].timeStamp, currentTestFrameTime() + kSamplingOffset);
    expect(events[0].position, Offset(7.5 / tester.view.devicePixelRatio, 0.0));

    // Now the system time is epoch + 20ms
    requestFrame();
    await tester.pump(const Duration(milliseconds: 10));
    expect(events.length, 2);
    expect(events[1].timeStamp, currentTestFrameTime() + kSamplingOffset);
    expect(events[1], isA<PointerMoveEvent>());
    expect(events[1].position, Offset(22.5 / tester.view.devicePixelRatio, 0.0));
    expect(events[1].delta, Offset(15.0 / tester.view.devicePixelRatio, 0.0));

    // Now the system time is epoch + 30ms
    requestFrame();
    await tester.pump(const Duration(milliseconds: 10));
    expect(events.length, 4);
    expect(events[2].timeStamp, currentTestFrameTime() + kSamplingOffset);
    expect(events[2], isA<PointerMoveEvent>());
    expect(events[2].position, Offset(37.5 / tester.view.devicePixelRatio, 0.0));
    expect(events[2].delta, Offset(15.0 / tester.view.devicePixelRatio, 0.0));
    expect(events[3].timeStamp, currentTestFrameTime() + kSamplingOffset);
    expect(events[3], isA<PointerUpEvent>());
  });

  testWidgets('Timer should be canceled when resampling stopped', (WidgetTester tester) async {
    // A timer will be started when event's timeStamp is larger than sampleTime.
    final packet = ui.PointerDataPacket(
      data: <ui.PointerData>[
        ui.PointerData(timeStamp: Duration(microseconds: DateTime.now().microsecondsSinceEpoch)),
      ],
    );
    GestureBinding.instance.resamplingEnabled = true;
    GestureBinding.instance.platformDispatcher.onPointerDataPacket!(packet);

    // Expected to stop resampling, but the timer keeps active if _timer?.cancel() not be called.
    GestureBinding.instance.resamplingEnabled = false;
  });

  testWidgets('PointerEvent resampling adapts to 90 Hz display without 120 Hz timer beats', (
    WidgetTester tester,
  ) async {
    Duration currentTestFrameTime() => Duration(
      milliseconds: TestWidgetsFlutterBinding.instance.clock.now().millisecondsSinceEpoch,
    );
    tester.view.display.refreshRate = 90.0;
    addTearDown(() {
      tester.view.display.resetRefreshRate();
      GestureBinding.instance.resamplingEnabled = false;
    });

    final Duration epoch = currentTestFrameTime();
    final data = <ui.PointerData>[
      ui.PointerData(viewId: tester.view.viewId, change: ui.PointerChange.add, timeStamp: epoch),
      ui.PointerData(viewId: tester.view.viewId, change: ui.PointerChange.down, timeStamp: epoch),
    ];
    for (var i = 1; i <= 10; i++) {
      data.add(
        ui.PointerData(
          viewId: tester.view.viewId,
          change: ui.PointerChange.move,
          physicalX: i * 10.0,
          timeStamp: epoch + Duration(microseconds: i * 5680),
        ),
      );
    }

    final events = <PointerEvent>[];
    await tester.pumpWidget(
      Directionality(
        textDirection: TextDirection.ltr,
        child: Listener(
          onPointerDown: (PointerDownEvent event) => events.add(event),
          onPointerMove: (PointerMoveEvent event) => events.add(event),
          onPointerUp: (PointerUpEvent event) => events.add(event),
          child: const Text('test'),
        ),
      ),
    );

    GestureBinding.instance.resamplingEnabled = true;
    const kSamplingOffset = Duration(microseconds: -6000);
    const kFrame90Hz = Duration(microseconds: 11111);
    GestureBinding.instance.samplingOffset = kSamplingOffset;
    GestureBinding.instance.platformDispatcher.onPointerDataPacket!(ui.PointerDataPacket(data: data));

    SchedulerBinding.instance.scheduleFrameCallback((_) {});
    await tester.pump(kFrame90Hz);
    expect(events.length, 1);
    expect(events[0], isA<PointerDownEvent>());
    final Duration firstTime = events[0].timeStamp;

    // Schedule next 90 Hz frame and pump 11.111 ms: no premature 8.333 ms
    // timer sample should have intervened, so exactly one move arrives with
    // delta equal to one 90 Hz frame.
    SchedulerBinding.instance.scheduleFrameCallback((_) {});
    await tester.pump(kFrame90Hz);
    expect(events.length, 2);
    expect(events[1], isA<PointerMoveEvent>());
    expect(events[1].timeStamp - firstTime, kFrame90Hz);

    // Pump one more 90 Hz frame to confirm steady 11.111 ms cadence.
    SchedulerBinding.instance.scheduleFrameCallback((_) {});
    await tester.pump(kFrame90Hz);
    expect(events.length, 3);
    expect(events[2], isA<PointerMoveEvent>());
    expect(events[2].timeStamp - events[1].timeStamp, kFrame90Hz);

    // Stop resampling so the periodic fallback timer is canceled before test exit.
    GestureBinding.instance.resamplingEnabled = false;
    await tester.pump(kFrame90Hz);
  });
}
