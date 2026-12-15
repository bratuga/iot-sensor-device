#pragma once

namespace settings {
enum class CommitResult { Saved, ReadFailed, MapFailed, ConfigFailed, RollbackFailed };

// Keep the previous NVS map if either verified write fails. The application
// calls this only after pump/valve OFF feedback; no reboot on failure.
template<class Store, class Text>
CommitResult commit(Store &store, const Text &map, bool withConfig) {
  typename Store::Snapshot previous;
  if (!store.snapshot(previous)) return CommitResult::ReadFailed;
  if (!store.writeMap(map))
    return store.restore(previous) ? CommitResult::MapFailed : CommitResult::RollbackFailed;
  if (withConfig && !store.saveGeneral())
    return store.restore(previous) ? CommitResult::ConfigFailed : CommitResult::RollbackFailed;
  return CommitResult::Saved;
}
} // namespace settings
