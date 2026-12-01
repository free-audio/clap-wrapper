#pragma once

struct Trace
{
  unsigned inputEvents;
  unsigned bypassEvents;
  unsigned inactiveBypassEvents;
  unsigned badFlushContext;
  unsigned activations;
  unsigned processes;
  unsigned resets;
  unsigned edits;
  double ordinaryValue;
  double bypassValue;
  double bypassAtActivation;
  unsigned bypassEventsAtActivation;
};
