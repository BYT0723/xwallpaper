#include <string.h>

#include "we_pulse_policy.h"

int xw_we_pulse_event_ignored(XWWePulseEvent event, XWWePulseEventType type,
                              int stream_alive) {
  if (!stream_alive)
    return 0;
  if (type != XW_WE_PULSE_CHANGE)
    return 0;
  return event == XW_WE_PULSE_EVENT_SINK || event == XW_WE_PULSE_EVENT_SOURCE;
}

int xw_we_pulse_capture_current(int stream_alive, const char *device,
                                const char *monitor, const char *default_sink,
                                const char *sink) {
  if (!stream_alive || !device || !monitor || !default_sink || !sink)
    return 0;
  if (!device[0] || !monitor[0] || !default_sink[0] || !sink[0])
    return 0;
  return strcmp(device, monitor) == 0 && strcmp(default_sink, sink) == 0;
}
