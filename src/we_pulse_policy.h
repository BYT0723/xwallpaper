#ifndef XW_WE_PULSE_POLICY_H
#define XW_WE_PULSE_POLICY_H

/* Pulse subscription events, stripped down to the ones that can move the
 * default-sink monitor. Kept free of libpulse so the policy is unit-tested
 * without a server. */
typedef enum {
  XW_WE_PULSE_EVENT_OTHER = 0,
  XW_WE_PULSE_EVENT_SINK,
  XW_WE_PULSE_EVENT_SOURCE,
  XW_WE_PULSE_EVENT_SERVER,
} XWWePulseEvent;

typedef enum {
  XW_WE_PULSE_CHANGE = 0,
  XW_WE_PULSE_ADD,
  XW_WE_PULSE_REMOVE,
} XWWePulseEventType;

/* A volume, mute or state change on any sink/source cannot move the
 * default monitor, so a live capture must survive it. Adds, removes and
 * server changes may, and a dead stream always needs a retake. */
int xw_we_pulse_event_ignored(XWWePulseEvent event, XWWePulseEventType type,
                              int stream_alive);

/* The live stream is still the one to keep: it records `monitor` and the
 * server's default sink is still the `sink` the stream was opened for. */
int xw_we_pulse_capture_current(int stream_alive, const char *device,
                                const char *monitor, const char *default_sink,
                                const char *sink);

#endif /* XW_WE_PULSE_POLICY_H */
