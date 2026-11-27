#include <stdio.h>

#include "harness.h"
#include "../src/we_pulse_policy.h"

static void test_ignored_events(void) {
  TEST_BEGIN("volume and state changes keep a live sink/source capture");
  TEST_CHECK_EQ_INT(
      xw_we_pulse_event_ignored(XW_WE_PULSE_EVENT_SINK, XW_WE_PULSE_CHANGE, 1), 1);
  TEST_CHECK_EQ_INT(
      xw_we_pulse_event_ignored(XW_WE_PULSE_EVENT_SOURCE, XW_WE_PULSE_CHANGE, 1), 1);

  TEST_BEGIN("adds, removes and server changes re-resolve the monitor");
  TEST_CHECK_EQ_INT(
      xw_we_pulse_event_ignored(XW_WE_PULSE_EVENT_SINK, XW_WE_PULSE_REMOVE, 1), 0);
  TEST_CHECK_EQ_INT(
      xw_we_pulse_event_ignored(XW_WE_PULSE_EVENT_SOURCE, XW_WE_PULSE_ADD, 1), 0);
  TEST_CHECK_EQ_INT(
      xw_we_pulse_event_ignored(XW_WE_PULSE_EVENT_SERVER, XW_WE_PULSE_CHANGE, 1), 0);
  TEST_CHECK_EQ_INT(
      xw_we_pulse_event_ignored(XW_WE_PULSE_EVENT_OTHER, XW_WE_PULSE_CHANGE, 1), 0);

  TEST_BEGIN("a dead stream re-resolves on any event");
  TEST_CHECK_EQ_INT(
      xw_we_pulse_event_ignored(XW_WE_PULSE_EVENT_SINK, XW_WE_PULSE_CHANGE, 0), 0);
  TEST_CHECK_EQ_INT(
      xw_we_pulse_event_ignored(XW_WE_PULSE_EVENT_SOURCE, XW_WE_PULSE_CHANGE, 0), 0);
}

static void test_capture_current(void) {
  TEST_BEGIN("an unrelated sink event keeps the live capture");
  TEST_CHECK_EQ_INT(
      xw_we_pulse_capture_current(1, "sink.monitor", "sink.monitor", "sink", "sink"), 1);

  TEST_BEGIN("a moved monitor retakes the stream");
  TEST_CHECK_EQ_INT(
      xw_we_pulse_capture_current(1, "other.monitor", "sink.monitor", "sink", "sink"), 0);
  TEST_CHECK_EQ_INT(
      xw_we_pulse_capture_current(1, NULL, "sink.monitor", "sink", "sink"), 0);

  TEST_BEGIN("a default-sink change retakes the stream");
  TEST_CHECK_EQ_INT(
      xw_we_pulse_capture_current(1, "sink.monitor", "sink.monitor", "new", "sink"), 0);
  TEST_CHECK_EQ_INT(
      xw_we_pulse_capture_current(1, "sink.monitor", "sink.monitor", NULL, "sink"), 0);
  TEST_CHECK_EQ_INT(
      xw_we_pulse_capture_current(1, "sink.monitor", "sink.monitor", "", ""), 0);

  TEST_BEGIN("a dead stream is never current");
  TEST_CHECK_EQ_INT(
      xw_we_pulse_capture_current(0, "sink.monitor", "sink.monitor", "sink", "sink"), 0);
}

int main(void) {
  TEST_SUITE("we_pulse_policy");
  test_ignored_events();
  test_capture_current();
  TEST_SUMMARY();
}
