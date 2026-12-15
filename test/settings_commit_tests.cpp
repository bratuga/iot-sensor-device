#include "SettingsCommit.h"
#include <cassert>
#include <iostream>
#include <string>

struct Store {
  struct Snapshot { bool exists; std::string body; };
  bool exists=true, readOk=true, mapOk=true, configOk=true, restoreOk=true;
  std::string map="old-map", config="old-config";
  unsigned configWrites=0, restores=0;
  bool snapshot(Snapshot &s) { s={exists,map}; return readOk; }
  bool writeMap(const std::string &value) { exists=true;map=value;return mapOk; }
  bool saveGeneral() { ++configWrites;if(configOk)config="new-config";return configOk; }
  bool restore(const Snapshot &s) { ++restores;if(restoreOk){exists=s.exists;map=s.body;}return restoreOk; }
};
int main() {
  using settings::CommitResult;
  Store good;
  assert(settings::commit(good,std::string("new-map"),true)==CommitResult::Saved);
  assert(good.map=="new-map"&&good.config=="new-config"&&good.restores==0);
  Store mapOnly;
  assert(settings::commit(mapOnly,std::string("new-map"),false)==CommitResult::Saved);
  assert(mapOnly.configWrites==0&&mapOnly.config=="old-config");
  Store unreadable;unreadable.readOk=false;
  assert(settings::commit(unreadable,std::string("new-map"),true)==CommitResult::ReadFailed);
  assert(unreadable.map=="old-map"&&unreadable.configWrites==0);
  Store badMap;badMap.mapOk=false;
  assert(settings::commit(badMap,std::string("new-map"),true)==CommitResult::MapFailed);
  assert(badMap.map=="old-map"&&badMap.configWrites==0&&badMap.restores==1);
  Store badConfig;badConfig.configOk=false;
  assert(settings::commit(badConfig,std::string("new-map"),true)==CommitResult::ConfigFailed);
  assert(badConfig.map=="old-map"&&badConfig.config=="old-config");
  Store firstSave;firstSave.exists=false;firstSave.map="";firstSave.configOk=false;
  assert(settings::commit(firstSave,std::string("new-map"),true)==CommitResult::ConfigFailed);
  assert(!firstSave.exists&&firstSave.map.empty());
  Store badRollback;badRollback.configOk=false;badRollback.restoreOk=false;
  assert(settings::commit(badRollback,std::string("new-map"),true)==CommitResult::RollbackFailed);
  std::cout << "PASS combined settings: verified map/general save, write failures and rollback\n";
}
