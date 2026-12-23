// =============================================================================
// TopologyRouter.h — airflow routing (C++ port of routing.js).
//
// Pure logic: given a parsed topology (ArduinoJson) and the set of active tools
// in priority order (most-recently-powered-on first, for most-recent-wins),
// compute the state every SELECTOR should be commanded into to route airflow
// from each active tool to the collector.
//
//   • Junctions (passive tees) are walked through transparently — the gate above
//     governs the whole group.
//   • Greedy priority: a tool wins its whole path only if no selector on it is
//     already committed by an earlier (higher-priority) tool to a DIFFERENT
//     state. Sharing a selector at the SAME state is fine (both flow).
//
// Dependency-free apart from ArduinoJson + the STL, so it host-compiles for the
// conformance test (test/test_topology_router.cpp) that cross-checks it against
// the JS engine — NO Arduino.h. The firmware controller layer feeds it the
// active-tool set and drives actuators from `states`.
// =============================================================================

#pragma once
#include <ArduinoJson.h>
#include <map>
#include <vector>
#include <string>
#include <cstring>

namespace topo {

// A selector that a lower-priority tool had to yield to an earlier one: both
// wanted it, in different states, and only one can have it. Surfaced (never
// resolved by last-writer-wins) so the UI can say WHY a tool isn't pulling —
// see routing.js's identically-shaped conflicts[].
struct Conflict {
  std::string              selectorId;
  std::string              winner;       // toolId that got the selector
  std::string              winnerState;
  std::vector<std::string> losers;       // toolIds blocked by it
};

struct Routing {
  std::map<std::string, std::string> states;    // selectorId -> stateId to command (closed if idle)
  std::map<std::string, bool>        reachable; // toolId -> won a clear open path right now
  std::vector<Conflict>              conflicts; // contested selectors, in selector order
};

inline bool _eq(JsonVariantConst v, const char* s) {
  const char* p = v.as<const char*>();
  return p && s && strcmp(p, s) == 0;
}

// A JSON string as a std::string, with a MISSING key giving "" rather than
// undefined behaviour.
//
// ArduinoJson returns a null const char* for an absent or non-string key, and
// std::string(nullptr) is UB — on the ESP32, a panic and a reboot. That matters
// here more than it looks, because TopologyStore::validateMinimal deliberately
// does not check for these keys: the UI's validateShop() is the authority, and
// the device's gate is a cheap structural one. So a document with an element
// missing `id`, or a duct missing `parent`, is PERSISTED to LittleFS and only
// then adopted — and the board then crashes on every subsequent boot, with
// nothing to do about it but erase the filesystem.
//
// Every place below that turns a document string into a std::string goes through
// this, and "" is what a missing one becomes.
//
// "" IS THEN TREATED AS "NOT ADDRESSABLE", not as a name — see _byId() and
// _parentDuct(), which drop such entries instead of indexing them. That
// distinction is load-bearing and was found by the malformed-document test in
// test_topology_router.cpp: with "" as an ordinary key, an element with no id
// and a duct with no parent both land on "" and ACCIDENTALLY CONNECT, so a
// broken layout routes a tool to a collector it has no duct to and reports it
// reachable. Reachable is the dangerous direction — it is what lets the blower
// start — so an unnamed piece is unreachable by construction.
inline std::string _str(JsonVariantConst v) {
  const char* p = v.as<const char*>();
  return p ? std::string(p) : std::string();
}

// One airflow graph, as three arrays rather than a document.
//
// This is the C++ half of systemView() in shared/device-model/shop.js, and it
// exists for the same reason: a shop holds N systems, each of which is a
// topology in its own right, and every function below this line is a statement
// about ONE blower. The JS version can afford to build a fresh object per system
// because it runs on a laptop. Here it has to be a VIEW — three JsonArrayConst
// handles pointing back into the one parsed document — because materialising a
// copy of every system's elements on an ESP32 would double the largest
// allocation in the firmware for no benefit.
//
// `controllers` is shop-level, not system-level: a board is mounted where the
// cable reaches and may drive selectors in any number of systems, so each view
// carries the same array (RFC §14).
struct SystemView {
  JsonArrayConst controllers;
  JsonArrayConst elements;
  JsonArrayConst ducts;
  const char*    id;
};

inline std::map<std::string, JsonObjectConst> _byId(const SystemView& t) {
  std::map<std::string, JsonObjectConst> m;
  for (JsonObjectConst e : t.elements) {
    std::string id = _str(e["id"]);
    if (id.empty()) continue;      // unnamed: nothing can duct to it — see _str()
    m[id] = e;
  }
  return m;
}
inline std::map<std::string, JsonObjectConst> _parentDuct(const SystemView& t) {
  std::map<std::string, JsonObjectConst> m;
  for (JsonObjectConst d : t.ducts) {
    std::string child = _str(d["child"]);
    if (child.empty()) continue;   // a duct to nowhere connects nothing
    if (m.find(child) == m.end()) m[child] = d;   // first duct wins (one parent per element)
  }
  return m;
}
inline const char* _closedState(JsonObjectConst sel) {
  for (JsonObjectConst s : sel["states"].as<JsonArrayConst>())
    if (s["isClosed"].as<bool>()) return s["id"].as<const char*>();
  return nullptr;
}

// Walk a tool up to the collector, collecting the (selectorId, stateId) each hop
// needs. Returns false for an orphan/broken chain (never reaches the collector).
inline bool _pathToCollector(const std::string& toolId,
                             std::map<std::string, JsonObjectConst>& byId,
                             std::map<std::string, JsonObjectConst>& parentDuct,
                             std::vector<std::pair<std::string, std::string>>& path) {
  std::string cur = toolId;
  for (int guard = 0; guard < 256; guard++) {
    auto eit = byId.find(cur); if (eit == byId.end()) return false;
    JsonObjectConst el = eit->second;
    if (_eq(el["type"], "collector")) return true;
    auto dit = parentDuct.find(cur); if (dit == parentDuct.end()) return false;   // orphan
    JsonObjectConst d = dit->second;
    std::string parentId = _str(d["parent"]);
    if (parentId.empty()) return false;   // duct names no parent: an orphan, not a link to ""
    auto pit = byId.find(parentId); if (pit == byId.end()) return false;
    JsonObjectConst parent = pit->second;
    if (_eq(parent["type"], "selector")) {
      const char* pb = d["parentBranch"].as<const char*>();
      JsonObjectConst branch;
      for (JsonObjectConst b : parent["branches"].as<JsonArrayConst>()) {
        if (pb && _eq(b["id"], pb)) { branch = b; break; }
      }
      // BOTH OF THESE ARE A DEAD END, and both used to fall through instead.
      //
      // routing.js has said `if (!branch || branch.role === 'blocked') return
      // null` since it was written; this side had neither check, so a duct
      // naming a branch that does not exist walked on with no hop recorded, and
      // a duct on a CAPPED branch was walked as though it were a tool branch.
      //
      // The second one is the dangerous half. The selector stays at its closed
      // state because nothing committed it, but the tool is reported reachable
      // — so no make fails, nothing holds the blower back, and it starts into a
      // sealed system. That is the one rule this project says it will not break,
      // and firmware and model disagreed about the same document.
      if (branch.isNull()) return false;
      if (_eq(branch["role"], "blocked")) return false;
      path.push_back({parentId, _str(branch["opensState"])});
    }
    cur = parentId;   // junctions & the collector fall through with no state
  }
  return false;
}

// `active` is the caller's priority order (most-recent-first for most-recent-wins).
//
// Under a shop the ids in `active` are PORT ids, not machine ids — one machine
// can hold several ports, and each is a separate leaf of the graph. Shop.h owns
// that expansion; from here down a port is simply what a tool has always been.
inline Routing computeRouting(const SystemView& topology, const std::vector<std::string>& active) {
  Routing out;
  auto byId = _byId(topology);
  auto parentDuct = _parentDuct(topology);

  std::map<std::string, std::vector<std::pair<std::string, std::string>>> paths;
  for (const auto& toolId : active) {
    std::vector<std::pair<std::string, std::string>> p;
    if (_pathToCollector(toolId, byId, parentDuct, p)) paths[toolId] = p;
    else out.reachable[toolId] = false;
  }

  std::map<std::string, std::string> committed;   // selectorId -> stateId (first commit wins)
  std::map<std::string, std::string> winnerOf;    // selectorId -> toolId that claimed it
  std::map<std::string, Conflict>    conflictBySel;
  for (const auto& toolId : active) {
    auto pit = paths.find(toolId);
    if (pit == paths.end()) continue;             // already unreachable
    auto& path = pit->second;
    std::string blockedSel;
    bool blocked = false;
    for (auto& hop : path) {
      auto c = committed.find(hop.first);
      if (c != committed.end() && c->second != hop.second) { blocked = true; blockedSel = hop.first; break; }
    }
    if (blocked) {
      out.reachable[toolId] = false;
      auto cit = conflictBySel.find(blockedSel);
      if (cit == conflictBySel.end())
        cit = conflictBySel.insert({blockedSel,
                Conflict{blockedSel, winnerOf[blockedSel], committed[blockedSel], {}}}).first;
      cit->second.losers.push_back(toolId);
      continue;
    }
    for (auto& hop : path)
      if (committed.find(hop.first) == committed.end()) {
        committed[hop.first] = hop.second;
        winnerOf[hop.first]  = toolId;
      }
    out.reachable[toolId] = true;
  }
  for (auto& kv : conflictBySel) out.conflicts.push_back(kv.second);

  // every selector defaults to its closed state; winners override
  for (JsonObjectConst e : topology.elements) {
    if (_eq(e["type"], "selector")) {
      const char* cs = _closedState(e);
      std::string sid = _str(e["id"]);
      if (sid.empty()) continue;   // unnamed selector: nothing can command it
      out.states[sid] = cs ? std::string(cs) : std::string();
    }
  }
  for (auto& kv : committed) out.states[kv.first] = kv.second;
  return out;
}

// Has this servo selector actually been calibrated?
//
// servoCommandAngle() below mirrors the JS resolver exactly, and the JS resolver
// DEFAULTS a missing referenceAngle to 0. That's fine for the UI, which greys
// out uncalibrated gates before it ever asks for an angle — but firmware must
// not act on that default: it would drive a real ball valve to a made-up
// position. Anything that COMMANDS hardware checks this first and refuses;
// anything that merely computes (tests, status) can call the resolver directly.
// Kept separate from the resolver so the C++/JS parity contract stays exact.
inline bool servoIsCalibrated(JsonObjectConst sel) {
  JsonObjectConst sv = sel["servo"];
  return !sv.isNull() && sv.containsKey("referenceAngle");
}

// Why a servo gate cannot be driven yet, in words for a person: no servo (never given one, or it was taken for another
// gate, shop-edit.js takeServo), or no positions. nullptr when it is set up, or is not a servo gate.
inline const char* notSetUp(JsonObjectConst sel) {
  const char* kind = sel["kind"] | "";
  if (strcmp(kind, "servoGate") != 0 && strcmp(kind, "servoManifold") != 0) return nullptr;
  JsonObjectConst sv = sel["servo"];
  if (!sv.containsKey("bus") && !sv.containsKey("channel")) return "it has no servo. Give it one from its board on the Boards page";
  if (!servoIsCalibrated(sel)) return "its positions aren't set. Set them on the Gates page";
  return nullptr;
}

// Servo command angle for a selector state: referenceAngle + offsetDeg, clamped.
// Returns INT32_MIN if the selector isn't a servo or the state has no offset.
inline int servoCommandAngle(JsonObjectConst sel, const char* stateId) {
  const char* kind = sel["kind"].as<const char*>();
  if (!kind || (strcmp(kind, "servoGate") != 0 && strcmp(kind, "servoManifold") != 0)) return INT32_MIN;
  for (JsonObjectConst s : sel["states"].as<JsonArrayConst>()) {
    if (_eq(s["id"], stateId)) {
      if (!s.containsKey("offsetDeg")) return INT32_MIN;
      JsonObjectConst sv = sel["servo"];
      int ref = sv["referenceAngle"] | 0;
      int lo  = sv["minAngle"] | 0;
      // A serial (bus) servo turns a whole circle, a PWM servo 180° — when the layout names no range. defaultMaxAngle()
      // in topology.js is the twin; 359 is nodelink kMaxBusAngle (this header cannot include NodeLink.h, which includes it).
      int hi  = sv["maxAngle"] | (sv.containsKey("bus") ? 359 : 180);
      int ang = ref + s["offsetDeg"].as<int>();
      if (ang < lo) ang = lo;
      if (ang > hi) ang = hi;
      return ang;
    }
  }
  return INT32_MIN;
}

} // namespace topo
