#pragma once
#include "HeatingRuntime.h"
namespace heating {
enum class RequestResult { Accepted, Inhibited, StorageFailure };
// Persist the operator's intention, never pretend actuator feedback has arrived.
template<class Persist, class Cancel>
RequestResult requestControl(Runtime& runtime, bool& requested, bool& resumePending,
                             bool on, bool inhibited, bool thermalPause, uint32_t now,
                             Persist persist, Cancel cancelPause) {
  if (!on) {
    requested = resumePending = false;
    cancelPause();
    runtime.stop(now);
    return !persist(false) ? RequestResult::StorageFailure : RequestResult::Accepted;
  }
  if (inhibited) return RequestResult::Inhibited;
  if (requested && (runtime.armed || thermalPause || resumePending)) return RequestResult::Accepted;
  if (thermalPause || !runtime.canArm(now)) return RequestResult::Inhibited;
  if (!requested && !persist(true)) return RequestResult::StorageFailure;
  requested = true;
  resumePending = false;
  runtime.arm(now);
  return RequestResult::Accepted;
}
}
