// =============================================================================
// test_nodebus.cpp — host conformance for the Stage-3b dispatch + execution layer.
//
// Covers the two pieces that stand between a routing decision and a moving
// valve, using a stub ActuatorBus in place of hardware:
//
//   NodeBus         — routes a selector to the right board by controllerId
//   TopologyRuntime — drains the sequencer's plan ONE MOVE AT A TIME
//
// The load-bearing assertions are the safety invariants, not the happy path:
//   • never two moves in flight at once (the 5V rail current mutex, RFC §7)
//   • make-before-break order survives the queue
//   • a move to an offline / unregistered node fails loudly, never silently
//   • the blower only starts against an already-open path, and never against a
//     sealed one (dead-head)
//
// Build + run via tools/ script `firmware:nodebus:test`.
// =============================================================================

#include <ArduinoJson.h>
#include "../control/TopologyRuntime.h"
#include "../control/RemoteRfPresser.h"
#include "../control/NodeLink.h"
#include <cstdio>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

static int passed = 0, failed = 0;
static void ok(const char* name, bool cond, const std::string& detail = "") {
  printf("  %s %s%s\n", cond ? "✓" : "✗", name,
         cond || detail.empty() ? "" : ("  — " + detail).c_str());
  cond ? passed++ : failed++;
}

static std::string slurp(const std::string& p) {
  std::ifstream f(p); std::stringstream ss; ss << f.rdbuf(); return ss.str();
}

// -----------------------------------------------------------------------------
// A bus that records what it was asked to do and stays "busy" until released,
// exactly as real hardware does mid-sweep.
// -----------------------------------------------------------------------------
struct StubBus : public topo::ActuatorBus {
  bool                     up      = true;
  bool                     moving  = false;
  bool                     accept  = true;
  std::vector<std::string> log;     // "selector->state", in issue order

  // ── sensing (tool-sensing RFC §5.6) ──────────────────────────────────────
  // What CONFIG this bus was last handed, flattened to "id@ch", plus how many
  // times it was configured at all — an empty list is a meaningful CONFIG, so
  // "was it called" and "what did it say" are different questions.
  std::vector<std::string> sensorCfg;
  int                      cfgCalls = 0;
  // Staged readings: sensorId -> (on, arrivedAtMs). Absent = never reported.
  std::map<std::string, std::pair<bool, uint32_t>> senses;

  // Setup-time jog, recorded the same way a move is.
  std::vector<std::string> jogs;   // "ch@angle" or "ch@detach", in issue order
  bool jog(int channel, int angle, bool detach) override {
    if (!accept) return false;
    jogs.push_back(std::to_string(channel) + "@" +
                   (detach ? std::string("detach") : std::to_string(angle)));
    return true;
  }

  // The collector's jobs on a node (2026-10-04).
  bool canRf = false, canBin = false;
  struct Press { int address, data; uint32_t tickUs, repeats; };
  std::vector<Press> presses;
  bool canPressRf() const override { return canRf; }
  bool watchesBin() const override { return canBin; }
  bool pressRf(uint8_t a, uint8_t d, uint32_t t, uint32_t r) override {
    if (!up || !canRf) return false;
    presses.push_back({a, d, t, r});
    return true;
  }

  // Plugs (2026-10-03): can this board poll them, and what it has reported.
  bool canPollPlugs = false;
  struct PlugRead { float watts; bool fault; uint32_t atMs; };
  std::map<std::string, PlugRead> plugReads;
  bool pollsPlugs() const override { return canPollPlugs; }
  bool plugReading(const char* id, float& w, bool& fault, uint32_t& at) const override {
    auto it = plugReads.find(std::string(id ? id : ""));
    if (it == plugReads.end()) return false;
    w = it->second.watts; fault = it->second.fault; at = it->second.atMs;
    return true;
  }

  // The fail-closed plan (D-85) it was last handed, flattened: "<ms>|ch@angle,..." ("" = none).
  std::string failsafeCfg;
  void configureSensors(JsonArrayConst sensors, JsonObjectConst failsafe = JsonObjectConst()) override {
    cfgCalls++;
    failsafeCfg.clear();
    if (!failsafe.isNull()) {
      failsafeCfg = std::to_string((long)(failsafe["closeAfterMs"] | 0L)) + "|";
      bool first = true;
      for (JsonObjectConst c : failsafe["close"].as<JsonArrayConst>()) {
        failsafeCfg += (first ? "" : ",") + std::to_string((int)(c["channel"] | -1)) + "@" +
                       (topo::_eq(c["drive"], "servo") ? std::to_string((int)(c["angle"] | -1)) : std::string("mm"));
        first = false;
      }
      JsonObjectConst sc = failsafe["stopCollector"];
      if (!sc.isNull()) failsafeCfg += std::string("|stop:") + (sc["sensorId"] | "?") + "@" + std::to_string((int)(sc["address"] | -1)) +
                                       "/" + std::to_string((int)(sc["data"] | -1));
    }
    sensorCfg.clear();
    for (JsonObjectConst sen : sensors) {
      if (topo::_eq(sen["kind"], "bin")) {
        sensorCfg.push_back(std::string(sen["sensorId"] | "?") + "=bin/inv" + std::to_string((int)(sen["invert"] | true)));
        continue;
      }
      if (topo::_eq(sen["kind"], "plug")) {
        sensorCfg.push_back(std::string(sen["sensorId"] | "?") + "=" + (sen["plug"] | "?") + "@" +
                            (sen["ip"] | "?") + ">=" + std::to_string((int)(sen["thresholdW"] | 0.0f)));
        continue;
      }
      sensorCfg.push_back(std::string(sen["sensorId"] | "?") + "@" +
                          std::to_string((int)(sen["channel"] | -1)));
    }
  }
  bool senseOf(const char* sensorId, bool& on, uint32_t& atMs) const override {
    auto it = senses.find(std::string(sensorId ? sensorId : ""));
    if (it == senses.end()) return false;
    on = it->second.first; atMs = it->second.second;
    return true;
  }

  bool online() const override { return up; }
  bool busy()   const override { return moving; }
  bool setState(const char* selectorId, JsonObjectConst, const char* stateId) override {
    if (!accept) return false;
    log.push_back(std::string(selectorId) + "->" + stateId);
    moving = true;                  // a real move takes time
    return true;
  }
  void settle() { moving = false; } // the sweep finished
};

static std::string joined(const std::vector<std::string>& v) {
  std::string s;
  for (size_t i = 0; i < v.size(); i++) { if (i) s += "|"; s += v[i]; }
  return s;
}

// Pump the runtime the way loop() does, settling each move as it completes.
// Returns the number of passes it took to go quiet.
static int drain(topo::TopologyRuntime& rt, std::vector<StubBus*> buses, int maxPasses = 50) {
  int passes = 0;
  while (passes++ < maxPasses) {
    rt.update();
    bool anyMoving = false;
    for (StubBus* b : buses) if (b->moving) { b->settle(); anyMoving = true; }
    if (!anyMoving && !rt.transitioning()) { rt.update(); break; }
  }
  return passes;
}

int main(int argc, char** argv) {
  std::string dir = argc > 1 ? argv[1] : "firmware/test/fixtures/";
  std::string twoGatesJson = slurp(dir + "twoGates.json");
  std::string twoSystemShopJson = slurp(dir + "twoSystemShop.json");
  if (twoGatesJson.empty()) { printf("bad twoGates.json\n"); return 2; }

  // ── a real shop layout, as the app writes it (compact, no whitespace) must fit the parse pool ──
  // The pool was sized for the ESP32's 4-byte pointers; on a 64-bit host the same tree needs half again as much, and a
  // 5.6 KB layout answered NoMemory — the native brain refused a perfectly good save (2026-10-06).
  {
    std::string shop = slurp(dir + "benchShop.json");
    topo::NodeBus nb; topo::TopologyRuntime rt; StubBus local;
    nb.setLocal(&local, "primary"); rt.begin(&nb);
    std::string err;
    ok("a real six-board shop layout is adopted", !shop.empty() && rt.adopt(shop.c_str(), shop.size(), err), err);
  }

  // ── one move at a time, in sequencer order ───────────────────────────────
  {
    StubBus local; topo::NodeBus nb; topo::TopologyRuntime rt;
    nb.setLocal(&local, "primary");
    rt.begin(&nb);
    std::string err;
    ok("adopt twoGates", rt.adopt(twoGatesJson.c_str(), twoGatesJson.size(), err), err);

    rt.setMachinePower("toolX", 200);
    ok("queued but nothing issued yet", local.log.empty() && rt.transitioning());

    rt.update();
    ok("first pass issues exactly one move", local.log.size() == 1, joined(local.log));
    ok("that move is gate1->open", joined(local.log) == "gate1->open", joined(local.log));

    // The invariant: while the servo is still sweeping, no second move goes out.
    rt.update(); rt.update(); rt.update();
    ok("no second move while busy", local.log.size() == 1, joined(local.log));

    // Then gate2 is re-closed: a machine switching on re-asserts every servo
    // gate in its system (2026-09-28), believed-closed or not. Still one at a
    // time, still after the make.
    local.settle();
    rt.update();
    ok("then the re-asserted close goes out", joined(local.log) == "gate1->open|gate2->closed", joined(local.log));
    local.settle();
    rt.update();
    ok("queue drained after the move settles", !rt.transitioning());
  }

  // ── make-before-break survives the queue ─────────────────────────────────
  {
    StubBus local; topo::NodeBus nb; topo::TopologyRuntime rt;
    nb.setLocal(&local, "primary");
    rt.begin(&nb);
    std::string err;
    rt.adopt(twoGatesJson.c_str(), twoGatesJson.size(), err);

    rt.setMachinePower("toolX", 200); drain(rt, {&local});
    local.log.clear();

    // toolY on and toolX off in one decision: gate2 must OPEN before gate1 CLOSES,
    // or the system seals momentarily with the blower running.
    rt.setMachinePower("toolY", 200);
    rt.setMachinePower("toolX", 0);
    drain(rt, {&local});
    ok("make (gate2->open) precedes break (gate1->closed)",
       joined(local.log) == "gate2->open|gate1->closed", joined(local.log));
    ok("both moves issued", local.log.size() == 2, joined(local.log));
  }

  // ── collector policy: ON only against an open path, OFF immediately ──────
  {
    StubBus local; topo::NodeBus nb; topo::TopologyRuntime rt;
    nb.setLocal(&local, "primary");
    rt.begin(&nb);
    std::string err;
    rt.adopt(twoGatesJson.c_str(), twoGatesJson.size(), err);

    rt.setMachinePower("toolX", 200);
    ok("collector still off while the gate is mid-move", !rt.collectorOn());
    drain(rt, {&local});
    ok("collector on once the path is open", rt.collectorOn());

    // Idle coasts rather than cutting (the dedicated coast-down block below owns
    // the timing); what matters here is that the brain has decided "no tools".
    rt.setMachinePower("toolX", 0);
    ok("idle → collector coasting, not cut", rt.collectorCoasting());
    // Idle HOLDS the gates where they are, so the blower coasts against an OPEN
    // path. This asserted the opposite until 2026-10-03 — it read the plan's
    // "all closed" destination, which is exactly the move being dropped — and the
    // app told the owner the collector was dead-headed after every tool stopped.
    ok("idle holds the gates → no dead-head risk", !rt.deadHeadRisk());
  }

  // ── controllerId dispatch across two boards ──────────────────────────────
  {
    // gate1 on the primary, gate2 on secondary "node2".
    DynamicJsonDocument d(4096);
    deserializeJson(d, R"({"schemaVersion":2,"controllers":[{"id":"primary","role":"primary"},{"id":"node2","role":"secondary"}],"systems":[{"id":"system-1","name":"Dust collection","elements":[{"id":"dc","type":"collector"},{"id":"gate1","type":"selector","controllerId":"primary","kind":"servoGate","states":[{"id":"open","isClosed":false,"offsetDeg":0},{"id":"closed","isClosed":true,"offsetDeg":90}],"branches":[{"id":"g1","opensState":"open","role":"tool"}],"servo":{"channel":0,"referenceAngle":10}},{"id":"gate2","type":"selector","controllerId":"node2","kind":"servoGate","states":[{"id":"open","isClosed":false,"offsetDeg":0},{"id":"closed","isClosed":true,"offsetDeg":90}],"branches":[{"id":"g2","opensState":"open","role":"tool"}],"servo":{"channel":0,"referenceAngle":10}},{"id":"toolX","type":"tool","machineId":"toolX"},{"id":"toolY","type":"tool","machineId":"toolY"}],"ducts":[{"child":"gate1","parent":"dc"},{"child":"gate2","parent":"dc"},{"child":"toolX","parent":"gate1","parentBranch":"g1"},{"child":"toolY","parent":"gate2","parentBranch":"g2"}]}],"machines":[{"id":"toolX","name":"toolX"},{"id":"toolY","name":"toolY"}]})");
    std::string js; serializeJson(d, js);

    StubBus local, node2;
    topo::NodeBus nb; topo::TopologyRuntime rt;
    nb.setLocal(&local, "primary");
    nb.registerRemote("node2", &node2);
    rt.begin(&nb);
    std::string err;
    rt.adopt(js.c_str(), js.size(), err);

    rt.setMachinePower("toolY", 200);
    drain(rt, {&local, &node2});
    ok("gate2 dispatched to node2", joined(node2.log) == "gate2->open", joined(node2.log));
    // Only the RE-ASSERTED close of gate1 (2026-09-28) — never gate2's open,
    // which belongs to node2. Dispatch is what this block is about.
    ok("the local bus gets only its own gate's re-close", joined(local.log) == "gate1->closed", joined(local.log));

    // ONE MACHINE PER SYSTEM, so starting toolX does not just open gate1 — it
    // takes the air from toolY and shuts gate2 as well, on the other board. The
    // switchover spans two controllers and is still make-before-break.
    node2.log.clear();
    local.log.clear();
    rt.setMachinePower("toolX", 200);
    drain(rt, {&local, &node2});
    ok("gate1 dispatched to the local bus", joined(local.log) == "gate1->open", joined(local.log));
    ok("and the loser's gate is shut on the OTHER board",
       joined(node2.log) == "gate2->closed", joined(node2.log));

    // ONE MOVE PER BOARD, NOT PER SHOP (2026-10-08): the mutex is about a board's own supply, so a busy local bus no
    // longer stalls a move on another board — but make-before-break still binds ACROSS boards: the local close waits
    // until the remote open has landed. Switching back to toolY is what needs the remote gate opened again — and it has
    // to be a rising EDGE to count as newest, so it stops first (see activationSeq).
    rt.setMachinePower("toolY", 0);
    drain(rt, {&local, &node2});
    local.log.clear(); node2.log.clear();
    local.moving = true;
    rt.setMachinePower("toolY", 200);        // newest again → wants gate2->open, then gate1->closed
    rt.update(); rt.update();
    ok("a busy board does not hold up a move on another board", joined(node2.log) == "gate2->open", joined(node2.log));
    local.settle();                       // the local board is free; node2's open is still moving
    rt.update(); rt.update();
    ok("...but the local close still waits for that open to land", local.log.empty(), joined(local.log));
    node2.settle();
    drain(rt, {&local, &node2});
    ok("and goes once it has (make-before-break across boards)", joined(local.log) == "gate1->closed",
       joined(local.log));
  }

  // ── offline and unregistered controllers fail loudly ─────────────────────
  {
    DynamicJsonDocument d(4096);
    deserializeJson(d, R"({"schemaVersion":2,"controllers":[{"id":"primary","role":"primary"},{"id":"ghost","role":"secondary"}],"systems":[{"id":"system-1","name":"Dust collection","elements":[{"id":"dc","type":"collector"},{"id":"gate1","type":"selector","controllerId":"ghost","kind":"servoGate","states":[{"id":"open","isClosed":false,"offsetDeg":0},{"id":"closed","isClosed":true,"offsetDeg":90}],"branches":[{"id":"g1","opensState":"open","role":"tool"}],"servo":{"channel":0,"referenceAngle":10}},{"id":"toolX","type":"tool","machineId":"toolX"}],"ducts":[{"child":"gate1","parent":"dc"},{"child":"toolX","parent":"gate1","parentBranch":"g1"}]}],"machines":[{"id":"toolX","name":"toolX"}]})");
    std::string js; serializeJson(d, js);

    // (a) controller never registered at all
    {
      StubBus local; topo::NodeBus nb; topo::TopologyRuntime rt;
      nb.setLocal(&local, "primary");
      rt.begin(&nb);
      std::string err;
      rt.adopt(js.c_str(), js.size(), err);
      rt.setMachinePower("toolX", 200);
      drain(rt, {&local});
      ok("unregistered controller → move fails, not silently dropped",
         rt.failedMoves().size() == 1 && rt.failedMoves()[0].selectorId == "gate1");
      ok("unregistered controller → nothing sent locally by mistake", local.log.empty());
      ok("collector never starts against an unopened path", !rt.collectorOn());
    }

    // (a2) a gate that cannot be driven yet says what it is missing, whatever its board said
    {
      auto why = [](const char* gate) { StaticJsonDocument<256> g; deserializeJson(g, gate); const char* w = topo::notSetUp(g.as<JsonObjectConst>()); return std::string(w ? w : ""); };
      ok("a gate with no servo says so", why(R"({"kind":"servoGate","servo":{"maxAngle":359}})").find("no servo") != std::string::npos);
      ok("one with a servo and no positions says that", why(R"({"kind":"servoManifold","servo":{"bus":3}})").find("positions aren't set") != std::string::npos);
      ok("one that is set up says nothing", why(R"({"kind":"servoGate","servo":{"bus":3,"referenceAngle":180}})").empty());
      ok("a sliding gate is not judged here", why(R"({"kind":"linear"})").empty());
    }

    // (b) registered but link down
    {
      StubBus local, ghost; ghost.up = false;
      topo::NodeBus nb; topo::TopologyRuntime rt;
      nb.setLocal(&local, "primary");
      nb.registerRemote("ghost", &ghost);
      rt.begin(&nb);
      std::string err;
      rt.adopt(js.c_str(), js.size(), err);
      rt.setMachinePower("toolX", 200);
      drain(rt, {&local, &ghost});
      ok("offline node → move recorded as failed",
         rt.failedMoves().size() == 1 && rt.failedMoves()[0].reason == "its board is offline",
         rt.failedMoves().empty() ? "<none>" : rt.failedMoves()[0].reason);
      ok("offline node → no command issued", ghost.log.empty());

      // A failure must OUTLIVE the next re-decision: every poll tick rebuilds
      // `failedMoves()`, so without a sticky record the status carried it for a
      // few hundred ms and the app could never show it (2026-10-03).
      auto stuckProblems = [&]() {
        DynamicJsonDocument st(4096);
        rt.writeStatus(st.to<JsonObject>());
        size_t n = 0;
        for (JsonObjectConst p : st["problems"].as<JsonArrayConst>())
          if (std::string(p["code"] | "") == "move-failed" && std::string(p["subject"]["id"] | "") == "gate1") n++;
        return n;
      };
      ok("failed move is a problem", stuckProblems() == 1);
      for (int i = 0; i < 20; i++) { rt.update(0); ghost.settle(); }
      ok("and is still one after many re-decisions", stuckProblems() == 1);
      ghost.up = true;
      rt.setMachinePower("toolX", 200);   // the sketch feeds watts every pass; that re-decides
      drain(rt, {&local, &ghost});
      ok("until the gate next moves", stuckProblems() == 0);
    }
  }

  // ── a selector with no controllerId is local (single-board shops) ─────────
  {
    DynamicJsonDocument d(4096);
    deserializeJson(d, R"({"schemaVersion":2,"controllers":[{"id":"primary","role":"primary"}],"systems":[{"id":"system-1","name":"Dust collection","elements":[{"id":"dc","type":"collector"},{"id":"gate1","type":"selector","kind":"servoGate","states":[{"id":"open","isClosed":false,"offsetDeg":0},{"id":"closed","isClosed":true,"offsetDeg":90}],"branches":[{"id":"g1","opensState":"open","role":"tool"}],"servo":{"channel":0,"referenceAngle":10}},{"id":"toolX","type":"tool","machineId":"toolX"}],"ducts":[{"child":"gate1","parent":"dc"},{"child":"toolX","parent":"gate1","parentBranch":"g1"}]}],"machines":[{"id":"toolX","name":"toolX"}]})");
    std::string js; serializeJson(d, js);

    StubBus local; topo::NodeBus nb; topo::TopologyRuntime rt;
    nb.setLocal(&local, "primary");
    rt.begin(&nb);
    std::string err;
    rt.adopt(js.c_str(), js.size(), err);
    rt.setMachinePower("toolX", 200);
    drain(rt, {&local});
    ok("no controllerId → driven locally", joined(local.log) == "gate1->open", joined(local.log));
  }

  // ── collector coast-down ─────────────────────────────────────────────────
  // Idle must not cut the blower dead: a spinning-down tool still throws dust,
  // and cutting on every brief pause short-cycles the motor. Time is injected,
  // so this asserts the real boundary rather than sleeping through it.
  {
    StubBus local; topo::NodeBus nb; topo::TopologyRuntime rt;
    nb.setLocal(&local, "primary");
    rt.begin(&nb);
    std::string err;
    ok("adopt for coast test", rt.adopt(twoGatesJson.c_str(), twoGatesJson.size(), err), err);

    const uint32_t t0 = 1000000;
    rt.setMachinePower("toolX", 200);
    for (int i = 0; i < 10; i++) { rt.update(t0); local.settle(); }
    ok("blower running with a tool on", rt.collectorOn());

    rt.setMachinePower("toolX", 0);
    rt.update(t0);
    ok("idle → coasting, still energized", rt.collectorOn() && rt.collectorCoasting());

    rt.update(t0 + topo::kDefaultCollectorOffDelayMs - 1);
    ok("still coasting one tick before expiry", rt.collectorOn());

    rt.update(t0 + topo::kDefaultCollectorOffDelayMs);
    ok("off once the coast expires", !rt.collectorOn() && !rt.collectorCoasting());

    // A tool restarting mid-coast cancels it — otherwise the blower would cut out
    // partway into the next cut.
    rt.setMachinePower("toolX", 200);
    for (int i = 0; i < 10; i++) { rt.update(t0 + 100); local.settle(); }
    rt.setMachinePower("toolX", 0);
    rt.update(t0 + 100);
    ok("coasting again after the tool stops", rt.collectorCoasting());
    rt.setMachinePower("toolX", 200);
    rt.update(t0 + 200);
    ok("restart cancels the coast", rt.collectorOn() && !rt.collectorCoasting());
    for (int i = 0; i < 10; i++) { rt.update(t0 + 99999); local.settle(); }
    ok("and it stays on well past the old deadline", rt.collectorOn());
  }

  // ── malformed input is rejected, not adopted ─────────────────────────────
  {
    StubBus local; topo::NodeBus nb; topo::TopologyRuntime rt;
    nb.setLocal(&local, "primary");
    rt.begin(&nb);
    std::string err;
    const char* junk = "{not json";
    ok("bad JSON rejected", !rt.adopt(junk, strlen(junk), err) && !rt.loaded());
    rt.setMachinePower("toolX", 200);
    rt.update();
    ok("no topology → no moves", local.log.empty());
  }

  // ── a layout without systems[] is refused, with a sentence ───────────────
  // The sentence is the point: it is what tells BAD LAYOUT apart from NO LAYOUT, which otherwise both read as one blue
  // LED. One system's elements and ducts at the top level is just malformed — no special words for an older format.
  {
    const std::string flat = R"({"controllers":[{"id":"primary","role":"primary"}],"elements":[{"id":"dc","type":"collector"}],"ducts":[]})";
    StubBus local; topo::NodeBus nb; topo::TopologyRuntime rt;
    nb.setLocal(&local, "primary");
    rt.begin(&nb);
    std::string err;
    ok("a layout without systems[] is refused", !rt.adopt(flat.c_str(), flat.size(), err) && !rt.loaded());
    ok("...and says why", err == "systems not an array", err);
  }

  // ── the CLAIM frames (nodelink.js hello/welcome) ─────────────────────────
  //
  // A node belongs to ONE primary. These pin the frame halves the sketch relies
  // on; the conversation itself (refusal, takeover, "nothing moved") is pinned
  // end-to-end by nodelink-conformance.js against the mock node, because the
  // node firmware is a sketch and can't be host-tested.
  {
    {
      DynamicJsonDocument f(256);
      topo::nodelink::buildHello(f.to<JsonObject>(), "dustgate-shop", "node-1");
      ok("HELLO carries the claim", std::string(f["primaryId"] | "") == "dustgate-shop");
      ok("...and no takeover by default", !f.containsKey("takeover"));
    }
    {
      DynamicJsonDocument f(256);
      topo::nodelink::buildHello(f.to<JsonObject>(), "dustgate-bench", "node-1", true);
      ok("HELLO takeover is explicit when asked for", (f["takeover"] | false) == true);
    }
    {
      DynamicJsonDocument f(512);
      topo::nodelink::buildWelcome(f.to<JsonObject>(), "node-1", "qtpy_s3", "1.0.0", 4, 0,
                                   "dustgate-shop", /*accepted=*/true);
      ok("WELCOME names the owner", std::string(f["claimedBy"] | "") == "dustgate-shop");
      ok("an accepted WELCOME carries no refusal", !f.containsKey("accepted"));
      ok("welcomeAccepted reads it as yes",
         topo::nodelink::welcomeAccepted(f.as<JsonObjectConst>()));
    }
    {
      DynamicJsonDocument f(512);
      topo::nodelink::buildWelcome(f.to<JsonObject>(), "node-1", "qtpy_s3", "1.0.0", 4, 0,
                                   "dustgate-shop", /*accepted=*/false);
      ok("a refusal is explicit", (f["accepted"] | true) == false);
      ok("...and still names who has the board",
         std::string(f["claimedBy"] | "") == "dustgate-shop");
      ok("welcomeAccepted reads it as no",
         !topo::nodelink::welcomeAccepted(f.as<JsonObjectConst>()));
    }
    {
      // The safe reading is the DEFAULT one: a node built before claims answers
      // with neither field, and its silence must mean "yes", not "maybe".
      DynamicJsonDocument f(512);
      deserializeJson(f, R"({"t":"WELCOME","v":1,"nodeId":"n","board":"b","fw":"1",
                             "caps":{"servos":4,"bus":0}})");
      ok("a legacy WELCOME is accepted",
         topo::nodelink::welcomeAccepted(f.as<JsonObjectConst>()));
    }
  }

  // ── NodeLink frames: the primary resolves, the secondary obeys ───────────
  {
    DynamicJsonDocument tg(16384);
    deserializeJson(tg, twoGatesJson);
    JsonObjectConst gate1;
    for (JsonObjectConst e : tg["systems"][0]["elements"].as<JsonArrayConst>())
      if (topo::_eq(e["id"], "gate1")) gate1 = e;

    // A SET must carry a resolved ANGLE, never a state name to interpret.
    // gate1: referenceAngle 10, open +0 / closed +90.
    {
      DynamicJsonDocument f(512);
      bool built = topo::nodelink::buildSetFrame(f.to<JsonObject>(), 7, "gate1", gate1, "open");
      ok("SET built for a calibrated gate", built);
      ok("SET resolves open → angle 10", (f["angle"] | -1) == 10, std::to_string(f["angle"] | -1));
      ok("SET carries drive=servo", std::string(f["drive"] | "") == "servo");
      ok("SET carries the channel", (f["channel"] | -1) == 0);
      ok("SET echoes seq + ids", (f["seq"] | 0) == 7 &&
         std::string(f["selectorId"] | "") == "gate1" &&
         std::string(f["stateId"] | "") == "open");
    }
    {
      DynamicJsonDocument f(512);
      topo::nodelink::buildSetFrame(f.to<JsonObject>(), 8, "gate1", gate1, "closed");
      ok("SET resolves closed → angle 100", (f["angle"] | -1) == 100, std::to_string(f["angle"] | -1));
    }

    // The safety refusal: an uncalibrated servo must NOT go on the wire. The
    // JS/C++ resolver both default a missing referenceAngle to 0, so without
    // this guard a real valve would be driven to a made-up position.
    {
      DynamicJsonDocument d(1024);
      deserializeJson(d, R"({"id":"g","kind":"servoGate",
        "states":[{"id":"open","isClosed":false,"offsetDeg":0}],
        "servo":{"channel":2}})");
      DynamicJsonDocument f(512);
      ok("SET refused for an uncalibrated servo",
         !topo::nodelink::buildSetFrame(f.to<JsonObject>(), 1, "g", d.as<JsonObjectConst>(), "open"));
    }
    // Likewise a linear state with no captured positionMm.
    {
      DynamicJsonDocument d(1024);
      deserializeJson(d, R"({"id":"s","kind":"linear","states":[{"id":"a","isClosed":false}]})");
      DynamicJsonDocument f(512);
      ok("SET refused for an uncalibrated linear state",
         !topo::nodelink::buildSetFrame(f.to<JsonObject>(), 1, "s", d.as<JsonObjectConst>(), "a"));
    }

    // Round-trip: what the primary builds is exactly what the secondary parses.
    {
      DynamicJsonDocument f(512);
      topo::nodelink::buildSetFrame(f.to<JsonObject>(), 42, "gate1", gate1, "closed");
      std::string wire; serializeJson(f, wire);

      DynamicJsonDocument in(512);
      deserializeJson(in, wire);
      topo::nodelink::SetCommand cmd;
      const char* err = nullptr;
      bool okParse = topo::nodelink::parseSetFrame(in.as<JsonObjectConst>(), cmd, err);
      ok("SET round-trips primary → wire → secondary", okParse, err ? err : "");
      ok("round-trip preserves angle/channel/seq",
         cmd.angle == 100 && cmd.channel == 0 && cmd.seq == 42 && cmd.isServo);
      ok("round-trip preserves ids",
         std::string(cmd.selectorId) == "gate1" && std::string(cmd.stateId) == "closed");
    }

    // A secondary must refuse malformed frames rather than default anything —
    // it moves only when told exactly where.
    {
      const char* bad[] = {
        R"({"t":"SET","seq":1,"selectorId":"g","stateId":"open","drive":"servo","channel":0})",       // no angle
        R"({"t":"SET","seq":1,"selectorId":"g","stateId":"open","drive":"servo","channel":0,"angle":400})", // out of range
        R"({"t":"SET","seq":1,"selectorId":"g","stateId":"open","drive":"wat","channel":0})",         // bad drive
        R"({"t":"SET","seq":1,"stateId":"open","drive":"servo","channel":0,"angle":10})",             // no selectorId
        R"({"t":"PING"})",                                                                             // not a SET
        // The linear half, which used to accept anything at all. Bounds mirror
        // validateFrame() in nodelink.js — PAIR, see CLAUDE.md.
        R"({"t":"SET","seq":1,"selectorId":"g","stateId":"open","drive":"linear","channel":0})",              // no positionMm
        R"({"t":"SET","seq":1,"selectorId":"g","stateId":"open","drive":"linear","channel":0,"positionMm":99999})",  // out of range
        R"({"t":"SET","seq":1,"selectorId":"g","stateId":"open","drive":"linear","channel":0,"positionMm":-99999})", // out of range, other way
        R"({"t":"SET","seq":1,"selectorId":"g","stateId":"open","drive":"linear","channel":0,"positionMm":"far"})",  // not a number at all
      };
      int refused = 0;
      for (const char* b : bad) {
        DynamicJsonDocument in(512);
        deserializeJson(in, b);
        topo::nodelink::SetCommand cmd;
        const char* err = nullptr;
        if (!topo::nodelink::parseSetFrame(in.as<JsonObjectConst>(), cmd, err)) refused++;
      }
      ok("secondary refuses every malformed SET", refused == 9, std::to_string(refused) + "/9");

      // ...and still ACCEPTS an ordinary linear move, so the bounds above are a
      // gate and not a wall.
      {
        DynamicJsonDocument in(512);
        deserializeJson(in, R"({"t":"SET","seq":7,"selectorId":"lin","stateId":"s2",)"
                            R"("drive":"linear","channel":0,"positionMm":95.4})");
        topo::nodelink::SetCommand cmd;
        const char* err = nullptr;
        bool okParse = topo::nodelink::parseSetFrame(in.as<JsonObjectConst>(), cmd, err);
        ok("secondary accepts an in-range linear SET", okParse, err ? err : "");
        ok("...and keeps its position", okParse && !cmd.isServo &&
           cmd.positionMm > 95.3f && cmd.positionMm < 95.5f);
      }

      // HOME FIRST (2026-10-07). Same cases as nodelink.test.js, same order.
      auto parse = [](const char* j, topo::nodelink::SetCommand& c) {
        DynamicJsonDocument in(512); deserializeJson(in, j); const char* e = nullptr;
        return topo::nodelink::parseSetFrame(in.as<JsonObjectConst>(), c, e);
      };
      topo::nodelink::SetCommand c1, c2, c3, c4;
      ok("a linear SET may ask to find home first",
         parse(R"({"t":"SET","seq":1,"selectorId":"g","stateId":"s","drive":"linear","channel":0,"positionMm":10,"home":true})", c1) && c1.home);
      ok("a home that is not true|false is rejected",
         !parse(R"({"t":"SET","seq":1,"selectorId":"g","stateId":"s","drive":"linear","channel":0,"positionMm":10,"home":"yes"})", c2));
      ok("home on a servo SET is rejected",
         !parse(R"({"t":"SET","seq":1,"selectorId":"g","stateId":"open","drive":"servo","channel":0,"angle":10,"home":true})", c3));
      {
        DynamicJsonDocument sel(512);
        deserializeJson(sel, R"({"kind":"linear","states":[{"id":"a","positionMm":10}],"homeFirst":true})");
        DynamicJsonDocument f1(512), f2(512);
        topo::nodelink::buildSetFrame(f1.to<JsonObject>(), 1, "g", sel.as<JsonObjectConst>(), "a");
        sel.remove("homeFirst");
        topo::nodelink::buildSetFrame(f2.to<JsonObject>(), 1, "g", sel.as<JsonObjectConst>(), "a");
        ok("the builder sets it only when asked", (f1["home"] | false) && !f2.containsKey("home"));
      }
      ok("absent means no", parse(R"({"t":"SET","seq":1,"selectorId":"g","stateId":"s","drive":"linear","channel":0,"positionMm":10})", c4) && !c4.home);

      // THE SERVO PULSE RANGE (2026-10-07). Same cases as nodelink.test.js, same order, literals asserted.
      ok("the default range is 400-2600", topo::nodelink::kDefaultServoMinUs == 400 && topo::nodelink::kDefaultServoMaxUs == 2600);
      ok("the bounds are 300-2800, at least 500 wide",
         topo::nodelink::kMinServoUs == 300 && topo::nodelink::kMaxServoUs == 2800 && topo::nodelink::kMinServoSpanUs == 500);
      const char* base = R"({"t":"SET","seq":1,"selectorId":"g","stateId":"open","drive":"servo","channel":0,"angle":90)";
      auto with = [&](const char* tail) { return std::string(base) + tail; };
      topo::nodelink::SetCommand r1, r2, r3, r4, r5, r6, r7;
      ok("a servo SET may carry the range", parse(with(R"(,"minUs":400,"maxUs":2600})").c_str(), r1));
      ok("...and it rides the frame", r1.minUs == 400 && r1.maxUs == 2600);
      ok("a SET without one is still valid", parse(with("}").c_str(), r2) && r2.minUs == 0 && r2.maxUs == 0);
      ok("half a range is rejected", !parse(with(R"(,"minUs":400})").c_str(), r3));
      ok("a pulse below 300 is rejected", !parse(with(R"(,"minUs":299,"maxUs":2600})").c_str(), r4));
      ok("a pulse above 2800 is rejected", !parse(with(R"(,"minUs":400,"maxUs":2801})").c_str(), r5));
      ok("a range narrower than 500 is rejected", !parse(with(R"(,"minUs":1200,"maxUs":1600})").c_str(), r6));
      ok("a fractional pulse is rejected", !parse(with(R"(,"minUs":400.5,"maxUs":2600})").c_str(), r7));
    }
  }

  // ── the clamp jack (2026-10-09) ──────────────────────────────────────────
  // Same cases as nodelink.test.js "the clamp jack", same order. The refusals are the primary's (NodeSession::onClamp,
  // test_nodesession.cpp): a node only builds the frame.
  {
    StaticJsonDocument<64> a, b;
    topo::nodelink::buildClamp(a.to<JsonObject>(), true);
    topo::nodelink::buildClamp(b.to<JsonObject>(), false);
    ok("a plugged-in clamp", std::string(a["t"] | "") == "CLAMP" && a["in"].is<bool>() && a["in"].as<bool>() && a.size() == 2);
    ok("an empty jack", std::string(b["t"] | "") == "CLAMP" && b["in"].is<bool>() && !b["in"].as<bool>() && b.size() == 2);
  }

  // ── the bin alert (2026-10-10) ───────────────────────────────────────────
  // Same cases as nodelink.test.js "the bin alert", same order.
  {
    using topo::nodelink::AlertLight;
    StaticJsonDocument<384> a, b;
    AlertLight la; la.bin = true;
    AlertLight lb; lb.suction = true;
    topo::nodelink::buildAlert(a.to<JsonObject>(), la);
    topo::nodelink::buildAlert(b.to<JsonObject>(), lb);
    ok("alert: a full bin", std::string(a["t"] | "") == "ALERT" && a["bin"].as<bool>() && !a["suction"].as<bool>() && a["shop"]["rgb"][0] == 0);
    ok("alert: an emptied bin, with the suction", !b["bin"].as<bool>() && b["suction"].as<bool>());
    AlertLight got; const char* err = nullptr;
    ok("alert: it parses on the node", topo::nodelink::parseAlertFrame(a.as<JsonObjectConst>(), got, err) && got.bin);
    const char* off = R"("shop":{"rgb":[0,0,0],"blink":false})";
    StaticJsonDocument<384> c; deserializeJson(c, std::string(R"({"t":"ALERT","suction":false,)") + off + "}");
    ok("alert: without `bin` it is refused", !topo::nodelink::parseAlertFrame(c.as<JsonObjectConst>(), got, err));
    StaticJsonDocument<384> d; deserializeJson(d, std::string(R"({"t":"ALERT","bin":1,"suction":false,)") + off + "}");
    ok("alert: a non-boolean `bin` is refused", !topo::nodelink::parseAlertFrame(d.as<JsonObjectConst>(), got, err));
    // the status lights (D-86) — same cases as nodelink.test.js, same order
    StaticJsonDocument<384> e; AlertLight le; le.suction = true; le.g = 64;
    topo::nodelink::buildAlert(e.to<JsonObject>(), le);
    ok("lights: the shop light rides it, resolved", e["shop"]["rgb"][1] == 64 && e["shop"]["blink"] == false);
    AlertLight back;
    ok("lights: ...and parses back the same", topo::nodelink::parseAlertFrame(e.as<JsonObjectConst>(), back, err) && back == le);
    StaticJsonDocument<192> n; deserializeJson(n, R"({"t":"ALERT","bin":false,"suction":false})");
    ok("lights: without a shop light it is refused", !topo::nodelink::parseAlertFrame(n.as<JsonObjectConst>(), got, err));
    auto shop = [&](const char* sh) {
      StaticJsonDocument<384> x; deserializeJson(x, std::string(R"({"t":"ALERT","bin":false,"suction":false,"shop":)") + sh + "}");
      AlertLight o; const char* er = nullptr; return topo::nodelink::parseAlertFrame(x.as<JsonObjectConst>(), o, er);
    };
    ok("lights: a channel past 255 is refused", !shop(R"({"rgb":[0,256,0],"blink":false})"));
    ok("lights: two channels are refused", !shop(R"({"rgb":[0,64],"blink":false})"));
    StaticJsonDocument<384> f; deserializeJson(f, std::string(R"({"t":"ALERT","bin":false,)") + off + "}");
    ok("lights: without `suction` it is refused", !topo::nodelink::parseAlertFrame(f.as<JsonObjectConst>(), got, err));
  }

  // ── two systems, two blowers ─────────────────────────────────────────────
  // Everything the runtime used to answer once it now answers per system. The
  // failure this guards against is the obvious one: a busy 4" system dragging
  // the idle 2.5" blower on with it, or an idle one cutting a running blower.
  {
    std::string shopJson = slurp(dir + "twoSystemShop.json");
    if (shopJson.empty()) { printf("bad twoSystemShop.json\n"); return 2; }
    // The 4" blower is switched by a plug of ours, like problems.test.js's plugged(); the 2.5" one is run by hand.
    {
      const std::string dc = "\"id\": \"dc-big\",\n          \"type\": \"collector\",";
      const size_t at = shopJson.find(dc);
      if (at == std::string::npos) { printf("fixture changed: no dc-big\n"); return 2; }
      shopJson.insert(at + dc.size(), "\n          \"control\": {\"outlet\": {\"gen\": 2, \"ip\": \"10.0.0.50\"}},");
    }

    StubBus local; topo::NodeBus nb; topo::TopologyRuntime rt;
    nb.setLocal(&local, "primary");
    rt.begin(&nb);
    std::string err;
    ok("adopt a two-system shop", rt.adopt(shopJson.c_str(), shopJson.size(), err), err);
    ok("both systems known", joined(rt.systemIds()) == "big|small", joined(rt.systemIds()));

    const uint32_t t0 = 2000000;

    // The jointer lives only on the 4" system.
    rt.setMachinePower("jointer", 200);
    for (int i = 0; i < 10; i++) { rt.update(t0); local.settle(); }
    ok("jointer runs the 4\" blower",       rt.collectorOn("big"));
    ok("and leaves the 2.5\" one alone",    !rt.collectorOn("small"));
    // Opened, then the other 4" gate re-closed (re-assert, 2026-09-28) — and
    // nothing on the 2.5" system, which this machine does not feed.
    ok("its own valve was opened",          joined(local.log) == "bv-jnt->open|bv-cab->closed", joined(local.log));
    local.log.clear();

    // The drill press lives only on the 2.5" system. Both blowers now run, which
    // a single collectorOn() could not have represented.
    rt.setMachinePower("drill-press", 200);
    for (int i = 0; i < 10; i++) { rt.update(t0); local.settle(); }
    ok("drill press runs the 2.5\" blower", rt.collectorOn("small"));
    ok("4\" blower still running",          rt.collectorOn("big"));
    ok("only the manifold moved",           joined(local.log) == "man->m2", joined(local.log));

    // Stopping one machine coasts ONLY its own blower.
    rt.setMachinePower("jointer", 0);
    rt.update(t0);
    ok("4\" coasting after its machine stops", rt.collectorOn("big") && rt.collectorCoasting("big"));
    ok("2.5\" not coasting — still working",   rt.collectorOn("small") && !rt.collectorCoasting("small"));

    rt.update(t0 + topo::kDefaultCollectorOffDelayMs);
    ok("4\" off once its coast expires",       !rt.collectorOn("big"));
    // The whole point: an unrelated system finishing must not stop this blower.
    ok("2.5\" unaffected by the other's coast", rt.collectorOn("small"));

    // A machine spanning both systems drives both at once, from one power event.
    rt.setMachinePower("drill-press", 0);
    rt.update(t0 + topo::kDefaultCollectorOffDelayMs * 2);
    local.log.clear();
    rt.setMachinePower("table-saw", 200);
    for (int i = 0; i < 10; i++) { rt.update(t0 + topo::kDefaultCollectorOffDelayMs * 2); local.settle(); }
    ok("one machine starts both blowers", rt.collectorOn("big") && rt.collectorOn("small"));

    // ── problems — the pair of problems.test.js, same cases, same order ──────
    {
      auto probs = [&](size_t& n) {
        static DynamicJsonDocument pd(8192);
        pd.clear();
        rt.writeStatus(pd.to<JsonObject>());
        n = pd["problems"].size();
        return pd["problems"].as<JsonArrayConst>();
      };
      size_t n = 0;
      // The 4" blower has a plug of ours here but no reading has ever arrived (that is a different state from
      // problems.test.js's unplugged one), so "nothing to say" is asserted for the blower that has no plug at all.
      auto first = probs(n);
      size_t aboutSmall = 0; for (JsonObjectConst o : first) if (std::string(o["subject"]["id"] | "") == "small") aboutSmall++;
      ok("problems: no plug configured, running → nothing to say", aboutSmall == 0);
      rt.setCollectorPlug("big", 1200.0f, true, 60000);   // the 4" plug starts answering: its "blind" cleared

      // A reading that is up and drawing is not a problem.
      rt.setCollectorPlug("big", 1200.0f, true, 60000);
      probs(n);
      ok("problems: a healthy blower lists none", n == 0);

      // A blower that never started is judged by the RUNTIME's clock for how long
      // it has been commanded on, not by the feed's age. A clamp's age is 0 for a
      // blower that is not drawing, which read "starting" for ever (2026-10-03).
      {
        const uint32_t t1 = t0 + topo::kDefaultCollectorOffDelayMs * 2 + 1000;
        rt.setCollectorPlug("big", 0.0f, true, 0);        // feed says: age 0
        rt.update(t1 + topo::kCollectorSpinupGraceMs * 3);
        ok("problems: a never-started blower is not-starting on the runtime's own clock",
           rt.collectorPlugStateFor("big") == topo::PlugState::NotStarting,
           topo::plugStateName(rt.collectorPlugStateFor("big")));
      }
      rt.setCollectorPlug("big", 0.0f, true, topo::kCollectorSpinupGraceMs);
      auto a = probs(n);
      ok("problems: a dead blower past the grace is one problem", n == 1);
      ok("problems: coded collector-no-start",
         std::string(a[0]["code"] | "") == "collector-no-start" &&
         std::string(a[0]["severity"] | "") == "bad" &&
         std::string(a[0]["subject"]["id"] | "") == "big");
      ok("problems: the device words the reason",
         std::string(a[0]["text"] | "") == "Commanded on but drawing nothing \xE2\x80\x94 check the breaker, the cord and the remote.",
         std::string(a[0]["text"] | ""));

      rt.setCollectorPlug("big", 0.0f, false, 0);
      auto b = probs(n);
      ok("problems: an unreachable plug while on is blind, not accused",
         n == 1 && std::string(b[0]["code"] | "") == "collector-blind");

      rt.raiseProblem("rf:big", "rf-gave-up", "bad", "system", "big", "Pressed 3 times.", 5);
      rt.raiseProblem("rf:big", "rf-gave-up", "bad", "system", "big", "Pressed 3 times.", 99);
      probs(n);
      ok("problems: a raised problem is listed once however often it is raised", n == 2);
      rt.clearProblem("rf:big");
      probs(n);
      ok("problems: and clears when the cause does", n == 1);

      // A blower DustGate cannot switch (no control.outlet, no control.rf) is run by hand. Watched and not drawing, the
      // person is ASKED to turn it on; it is never accused of failing to start something nobody commanded.
      rt.setCollectorPlug("small", 0.0f, true, topo::kCollectorSpinupGraceMs);
      auto c = probs(n);
      std::string manualCode, manualText;
      for (JsonObjectConst o : c) if (std::string(o["subject"]["id"] | "") == "small") { manualCode = o["code"] | ""; manualText = o["text"] | ""; }
      ok("problems: a hand-run blower that is not drawing is asked for, not accused", manualCode == "collector-needs-start", manualCode);
      ok("problems: the device words the request",
         manualText == "A tool is running and the dust collector isn't \xE2\x80\x94 please turn it on.", manualText);
      rt.setCollectorPlug("small", 0.0f, false, 0);
      probs(n);
      ok("problems: a hand-run blower whose plug is silent says nothing (the plug has its own problem)", n == 1);

      // A full bin is a fact the beam reports: red, worded by the device. (The runtime reports a bin only once its
      // caller feeds one, which is what "something watches it" means on this side.)
      const size_t before = n;
      rt.setBinFull("big", true);
      auto bf = probs(n);
      std::string binCode, binSev, binText;
      for (JsonObjectConst o : bf) if (std::string(o["code"] | "") == "bin-full") { binCode = o["code"] | ""; binSev = o["severity"] | ""; binText = o["text"] | ""; }
      ok("problems: a full bin is one problem", n == before + 1 && binCode == "bin-full" && binSev == "bad");
      ok("problems: the device words the bin",
         binText == "The dust bin is full \xE2\x80\x94 empty it before the next cut.", binText);
      rt.setBinFull("big", false);
      probs(n);
      ok("problems: and clears when it is emptied", n == before);

      // Two gates on one board port (D-88): the layout is kept, neither gate is moved, and each is a problem the device words.
      {
        DynamicJsonDocument tg(16384);
        deserializeJson(tg, twoGatesJson);
        for (JsonObject e : tg["systems"][0]["elements"].as<JsonArray>())
          if (topo::_eq(e["id"], "gate2")) e["servo"]["channel"] = 0;
        std::string clash; serializeJson(tg, clash);
        StubBus lb; topo::NodeBus nb2; topo::TopologyRuntime r2;
        nb2.setLocal(&lb, "primary");
        r2.begin(&nb2);
        std::string e2;
        const bool kept = r2.adopt(clash.c_str(), clash.size(), e2);
        r2.settleAtBoot();
        for (int i = 0; i < 10; i++) { r2.update(t0); lb.settle(); }
        DynamicJsonDocument sd(8192);
        r2.writeStatus(sd.to<JsonObject>());
        std::vector<std::string> ids, texts; std::string sev, st;
        for (JsonObjectConst o : sd["problems"].as<JsonArrayConst>())
          if (std::string(o["code"] | "") == "gate-shares-channel") {
            ids.push_back(o["subject"]["id"] | ""); texts.push_back(o["text"] | "");
            sev = o["severity"] | ""; st = o["subject"]["type"] | "";
          }
        ok("problems: two gates on one port are a problem each",
           kept && ids.size() == 2 && ids[0] == "gate1" && ids[1] == "gate2" && sev == "bad" && st == "selector", e2);
        ok("problems: the device words the fix",
           !texts.empty() && texts[0] == "Wired to the same board port as another gate, so DustGate won't move either \xE2\x80\x94 give each gate its own port on the layout.",
           texts.empty() ? "" : texts[0]);
        lb.log.clear();
        r2.setMachinePower("toolX", 1500);
        for (int i = 0; i < 10; i++) { r2.update(t0 + 1000); lb.settle(); }
        ok("problems: and the gate its tool needs is not moved", joined(lb.log).find("gate1") == std::string::npos, joined(lb.log));
      }
    }
    // Concatenated per system in document order, never interleaved. The jointer
    // valve is still open here (idle-HOLD left it where it was), so the big
    // system contributes a make AND a break — and the small system's move lands
    // after BOTH of them, not between them. Interleaving would put man->m1
    // between bv-cab->open and bv-jnt->closed, which is the dead-head window the
    // sequencer exists to close.
    ok("moves grouped by system, big first",
       joined(local.log) == "bv-cab->open|bv-jnt->closed|man->m1", joined(local.log));

    // The status blob has to carry the per-system truth, or the UI can only ever
    // show one blower and will show the wrong one half the time.
    DynamicJsonDocument st(8192);
    rt.writeStatus(st.to<JsonObject>());
    ok("status reports both systems",
       st["systems"]["big"]["collectorOn"] == true && st["systems"]["small"]["collectorOn"] == true);
    ok("status keys tools by machine", st["tools"]["table-saw"]["active"] == true);
    ok("status rolls up the machine verdict",
       std::string(st["machines"]["table-saw"]["status"] | "") == "routed",
       std::string(st["machines"]["table-saw"]["status"] | ""));
    ok("status keys reachability by port", st["reachable"]["ts-cabinet"] == true &&
                                           st["reachable"]["ts-overarm"] == true);
  }

  // ── a CT-sensed tool drives the routing brain (RFC §5.6) ────────────────
  //
  // The half that was missing until 2026-09-15: the frames existed and nothing
  // sent or consumed them. These assert the PRIMARY's side — that the layout
  // becomes a CONFIG, and that a reported bit turns into a routed tool.
  {
    // twoGates with toolX watched by a clamp on channel 2 of this board.
    //
    // ON THE MACHINE, NOT THE ELEMENT. A tool's clamp lives where its plug does; reading it off the port element is
    // what the shipping code did until 2026-09-15, and the old single-system fixture that used to be here AGREED with
    // the bug (its tool elements were their own machines), so the suite stayed green while no clamp ever reached a node.
    DynamicJsonDocument tg(16384);
    deserializeJson(tg, twoGatesJson);
    for (JsonObject m : tg["machines"].as<JsonArray>()) {
      if (topo::_eq(m["id"], "toolX")) {
        JsonObject ct = m.createNestedObject("sensor").createNestedObject("ct");
        ct["channel"] = 2;   // no controllerId — "this board"
      }
    }
    std::string ctJson; serializeJson(tg, ctJson);

    StubBus local; topo::NodeBus nb; topo::TopologyRuntime rt;
    nb.setLocal(&local, "primary");
    rt.begin(&nb);
    std::string err;
    ok("adopt a layout with a CT", rt.adopt(ctJson.c_str(), ctJson.size(), err), err);

    // Adopting is what configures the boards — the layout is the only thing
    // that knows a clamp exists.
    ok("adopting pushes a CONFIG", local.cfgCalls > 0);
    ok("...naming the tool and its pad", joined(local.sensorCfg) == "toolX@2",
       joined(local.sensorCfg));

    // Nothing has reported yet. ABSENT IS OFF (RFC §5.6a) — and it must not
    // route, because a tool that has never been heard from is not running.
    rt.update(1000);
    drain(rt, { &local });
    ok("a tool that has never reported does not route", local.log.empty(),
       joined(local.log));

    // THE EVENT: the clamp says the planer is running. One bit in, and the
    // whole make-before-break machine downstream of it should engage.
    local.log.clear();
    local.senses["toolX"] = { true, 1000 };
    rt.update(1000);
    drain(rt, { &local });
    ok("a CT reporting ON routes the tool", !local.log.empty(), joined(local.log));

    // ...and off again.
    local.log.clear();
    local.senses["toolX"] = { false, 2000 };
    rt.update(2000);
    drain(rt, { &local });
    DynamicJsonDocument st(8192);
    rt.writeStatus(st.to<JsonObject>());
    ok("a CT reporting OFF stops asking for the collector",
       st["tools"]["toolX"]["active"] == false);

    // STALE IS OFF TOO, for now. A reading older than kSenseStaleMs cannot be
    // trusted, and the safe reading of "I do not know" is the one that leaves
    // the shop dusty rather than the blower running.
    local.senses["toolX"] = { true, 1000 };
    rt.update(1000 + topo::nodelink::kSenseStaleMs + 1);
    DynamicJsonDocument st2(8192);
    rt.writeStatus(st2.to<JsonObject>());
    ok("a reading older than kSenseStaleMs is not believed",
       st2["tools"]["toolX"]["active"] == false);

    // ...but a reading INSIDE the window still is, or the check above would be
    // passing for the wrong reason.
    local.senses["toolX"] = { true, 1000 };
    rt.update(1000 + topo::nodelink::kSenseStaleMs - 1);
    DynamicJsonDocument st3(8192);
    rt.writeStatus(st3.to<JsonObject>());
    ok("a reading inside the window is", st3["tools"]["toolX"]["active"] == true);

    // MANUAL BEATS THE CLAMP, the same way it beats a plug: the override exists
    // for "run it anyway", and a poll tick reporting off a second later would
    // make the button look broken.
    rt.setMachineManual("toolX", true);
    local.senses["toolX"] = { false, 9000 };
    rt.update(9000);
    DynamicJsonDocument st4(8192);
    rt.writeStatus(st4.to<JsonObject>());
    ok("a manual override outranks an off CT", st4["tools"]["toolX"]["active"] == true);
    rt.setMachineManual("toolX", false);

    // USING ANOTHER TOOL ENDS A HAND-SWITCHED ONE (jeff, 2026-10-06): switching a second tool on by hand releases the
    // first, so switching the second off leaves the system idle instead of swinging back to a tool nobody is using.
    rt.setMachineManual("toolX", true);
    rt.setMachineManual("toolY", true);
    ok("switching a second tool on releases the first", !rt.machineIsManual("toolX") && rt.machineIsManual("toolY"));
    rt.setMachineManual("toolY", false);
    DynamicJsonDocument st5(8192);
    rt.writeStatus(st5.to<JsonObject>());
    ok("...so switching it off leaves nothing running", st5["tools"]["toolX"]["active"] == false && st5["tools"]["toolY"]["active"] == false);
    // A tool that STARTS by itself (a plug, a clamp) is the same signal.
    rt.setMachineManual("toolX", true);
    rt.setMachinePower("toolY", 500.0f);
    ok("a tool that starts on its own releases a hand-switched one", !rt.machineIsManual("toolX"));
    rt.setMachinePower("toolY", 0.0f);
    // ...and a level is not an edge: a tool already running does not keep clearing manual claims every poll.
    rt.setMachinePower("toolY", 500.0f);
    rt.setMachineManual("toolX", true);
    rt.setMachinePower("toolY", 500.0f);
    ok("a tool that was already running does not release one switched on after it", rt.machineIsManual("toolX"));
    rt.setMachineManual("toolX", false);
    rt.setMachinePower("toolY", 0.0f);
  }

  // ── A JOG RESOLVES THE BOARD THE SAME WAY A MOVE DOES ───────────────────
  //
  // The gate configurator's jog used to resolve its own board: a literal ==
  // against each bus's nodeId(), in the sketch, beside a separate primary/remote
  // branch. NodeBus::busForController() resolves a MOVE through the topology's
  // alias map with bareHost() normalising ".local" and case — so the two agreed
  // only while a controllerId was spelled exactly like its paired host.
  //
  // Rename a board and they diverge: gates keep moving and every jog lands on
  // "[UI] Jog for unknown controller". From the shop that reads as "the
  // configurator is broken on nodes", which is the wrong thing to go looking at.
  //
  // jog() is on the ActuatorBus seam now and the sketch just calls
  // busForController(). These assert the three spellings that used to fail.
  {
    StubBus local, node;
    topo::NodeBus nb;
    nb.setLocal(&local, "primary");
    nb.registerRemote("dustgate-planer", &node);
    // The layout calls the board "Planer gate"; the pairing knows it as a host.
    nb.setAlias("Planer gate", "dustgate-planer");

    ok("a jog by ALIAS reaches the node",
       nb.busForController("Planer gate") == &node);
    ok("a jog by HOST still reaches the node",
       nb.busForController("dustgate-planer") == &node);
    ok("...and so does the fully-qualified name",
       nb.busForController("dustgate-planer.local") == &node);
    ok("...and a different case", nb.busForController("DustGate-Planer") == &node);
    // An empty controllerId has always meant THIS BOARD; the sketch's own
    // primary/remote branch is gone because this already says it.
    ok("an empty controllerId is this board", nb.busForController("") == &local);
    ok("so is the primary's own id", nb.busForController("primary") == &local);
    ok("an unpaired board resolves to nothing",
       nb.busForController("dustgate-ghost") == nullptr);

    // And the call actually carries through, detach included.
    topo::ActuatorBus* b = nb.busForController("Planer gate");
    ok("the jog is delivered", b && b->jog(2, 137, false));
    ok("...with the channel and angle intact", joined(node.jogs) == "2@137",
       joined(node.jogs));
    b->jog(2, 0, true);
    ok("a detach is delivered too", joined(node.jogs) == "2@137|2@detach",
       joined(node.jogs));
  }

  // ── A CLAMP LIVES ON THE MACHINE, NOT ON THE PORT ───────────────────────
  //
  // THE SHAPE THE CONFIGURATOR ACTUALLY WRITES, and it went untested until
  // 2026-09-16 — which is exactly how the shipping path stayed broken while
  // every assertion above passed: the fixture then was a single-system document whose tool elements were their own
  // machines, so reading `element.sensor.ct` worked there and nowhere else.
  //
  // In a shop the clamp is on `machines[]`, exactly like `sensor.outlet`,
  // because a machine is ONE box however many ports it has. TopologyRuntime read
  // the element, found null for every tool the UI writes, and pushed an empty
  // CONFIG. The node then never sampled and nothing reported a fault anywhere:
  // a clamp paired in the app was silently inert.
  //
  // Two assertions, and the second is the one that old fixture could never make:
  //   • the spec is named for the MACHINE, because that id comes back in SENSE
  //     and goes straight into setMachinePower(), which is keyed by machine
  //   • a two-port machine yields ONE spec, not one per port
  {
    DynamicJsonDocument sh(24576);
    deserializeJson(sh, twoSystemShopJson);
    for (JsonObject m : sh["machines"].as<JsonArray>()) {
      if (!topo::_eq(m["id"], "table-saw")) continue;
      m.remove("sensor");   // a plug AND a clamp on one machine is refused upstream
      m.createNestedObject("sensor").createNestedObject("ct")["channel"] = 1;
    }
    std::string j; serializeJson(sh, j);

    StubBus local; topo::NodeBus nb; topo::TopologyRuntime rt;
    nb.setLocal(&local, "primary");
    rt.begin(&nb);
    std::string err;
    ok("adopt a v2 shop with a clamp on a machine", rt.adopt(j.c_str(), j.size(), err), err);
    ok("the CONFIG names the MACHINE, not the port",
       joined(local.sensorCfg) == "table-saw@1", joined(local.sensorCfg));

    // table-saw has a port in EACH system (ts-cabinet, ts-overarm). One clamp.
    ok("a two-port machine sends ONE spec", local.sensorCfg.size() == 1,
       std::to_string(local.sensorCfg.size()));

    // And the id round-trips: what the node echoes back is what routes.
    local.log.clear();
    local.senses["table-saw"] = { true, 1000 };
    rt.update(1000);
    DynamicJsonDocument st(8192);
    rt.writeStatus(st.to<JsonObject>());
    ok("a SENSE keyed by machine id routes the machine",
       st["tools"]["table-saw"]["active"] == true);
  }

  // ── a CLAMPED COLLECTOR feeds the plug path, not the machine path ───────
  //
  // A tool's reading answers "should the blower run"; a COLLECTOR's answers
  // "did the press we sent actually land" — every way DustGate commands a
  // blower is stateless, so this is the only thing that can say. Different
  // question, different consumer: setMachinePower() would find no such machine
  // and do nothing at all, silently.
  {
    DynamicJsonDocument tg(16384);
    deserializeJson(tg, twoGatesJson);
    // STILL ON THE ELEMENT, deliberately: a collector has no machine behind it,
    // which is exactly the asymmetry clampOf() exists to express.
    for (JsonObject e : tg["systems"][0]["elements"].as<JsonArray>())
      if (topo::_eq(e["type"], "collector"))
        e.createNestedObject("sensor").createNestedObject("ct")["channel"] = 0;
    std::string j; serializeJson(tg, j);

    StubBus local; topo::NodeBus nb; topo::TopologyRuntime rt;
    nb.setLocal(&local, "primary");
    rt.begin(&nb);
    std::string err;
    ok("adopt a clamped collector", rt.adopt(j.c_str(), j.size(), err), err);
    ok("the collector's clamp is configured too", joined(local.sensorCfg) == "dc@0",
       "cfg=[" + joined(local.sensorCfg) + "] calls=" + std::to_string(local.cfgCalls));

    // Nothing reported: the blower's plug reads unreachable rather than "off",
    // because never-heard-from is not the same as measured-at-zero.
    rt.update(1000);
    DynamicJsonDocument a(8192);
    rt.writeStatus(a.to<JsonObject>());
    // twoGates' one system is "system-1".
    ok("an unreported clamp leaves the blower plug unreachable",
       a["systems"]["system-1"]["plug"]["reachable"] == false);

    // Reporting ON must reach the PLUG state, which is what judges whether a
    // stateless press landed.
    local.senses["dc"] = { true, 1000 };
    rt.update(1000);
    DynamicJsonDocument b(8192);
    rt.writeStatus(b.to<JsonObject>());
    ok("a clamped collector reporting ON is seen as drawing",
       (b["systems"]["system-1"]["plug"]["watts"] | 0.0f) > topo::kCollectorRunningW,
       std::to_string(b["systems"]["system-1"]["plug"]["watts"] | 0.0f));

    local.senses["dc"] = { false, 2000 };
    rt.update(2000);
    DynamicJsonDocument c(8192);
    rt.writeStatus(c.to<JsonObject>());
    ok("...and OFF is seen as not drawing",
       (c["systems"]["system-1"]["plug"]["watts"] | -1.0f) == 0.0f,
       std::to_string(c["systems"]["system-1"]["plug"]["watts"] | -1.0f));
  }

  // ── a CT on ANOTHER board, and removing one ─────────────────────────────
  {
    DynamicJsonDocument tg(16384);
    deserializeJson(tg, twoGatesJson);
    tg["controllers"].as<JsonArray>().createNestedObject()["id"] = "planer-node";
    for (JsonObject m : tg["machines"].as<JsonArray>()) {
      if (topo::_eq(m["id"], "toolY")) {
        JsonObject ct = m.createNestedObject("sensor").createNestedObject("ct");
        ct["controllerId"] = "planer-node";
        ct["channel"]      = 0;
      }
    }
    std::string j; serializeJson(tg, j);

    StubBus local, node; topo::NodeBus nb; topo::TopologyRuntime rt;
    nb.setLocal(&local, "primary");
    nb.registerRemote("planer-node", &node);
    rt.begin(&nb);
    std::string err;
    rt.adopt(j.c_str(), j.size(), err);

    ok("a CT on a node is configured on THAT board",
       joined(node.sensorCfg) == "toolY@0", joined(node.sensorCfg));
    // The local board carries no clamp in this layout, and must be told so
    // explicitly — an empty list is how a sensor gets removed, so a board that
    // simply stopped being mentioned would go on reporting a dead tool.
    ok("...and the local board is told it has none",
       local.cfgCalls > 0 && local.sensorCfg.empty(),
       std::to_string(local.cfgCalls) + " / " + joined(local.sensorCfg));

    // Re-adopting WITHOUT the clamp must clear it, not leave it behind.
    DynamicJsonDocument plain(16384);
    deserializeJson(plain, twoGatesJson);
    plain["controllers"].as<JsonArray>().createNestedObject()["id"] = "planer-node";
    std::string j2; serializeJson(plain, j2);
    rt.adopt(j2.c_str(), j2.size(), err);
    ok("re-adopting without the CT clears the board",
       node.sensorCfg.empty(), joined(node.sensorCfg));
  }

  // ── fail closed (D-85) — the PAIR of nodelink.test.js's "fail closed" block, same cases, same order ──
  {
    using namespace topo::nodelink;
    ok("F1 the default delay is 30 s", kDefaultFailsafeCloseMs == 30000);
    ok("F2 the bounds are 10 s to 10 min, six gates", kMinFailsafeCloseMs == 10000 && kMaxFailsafeCloseMs == 600000 && kMaxFailsafeGates == 6);
    auto parse = [](const char* json, FailsafePlan& plan) {
      DynamicJsonDocument d(2048); deserializeJson(d, json);
      SensorSpec specs[kMaxSensorsPerNode]; size_t n = 0; const char* err = nullptr;
      return parseConfigFrame(d.as<JsonObjectConst>(), specs, kMaxSensorsPerNode, n, plan, err);
    };
    auto with = [](const std::string& fs) {
      return std::string(R"({"t":"CONFIG","seq":5,"sensors":[],"failsafe":)") + fs + "}";
    };
    const std::string good = R"({"closeAfterMs":30000,"minUs":400,"maxUs":2600,"close":[{"drive":"servo","channel":0,"angle":100},{"drive":"linear","channel":0,"positionMm":12.5}]})";
    FailsafePlan plan;
    ok("F3 a CONFIG may carry a failsafe", parse(with(good).c_str(), plan));
    ok("F4 ...the delay and the resolved close commands ride it",
       plan.closeAfterMs == 30000 && plan.n == 2 && plan.close[0].isServo && plan.close[0].angle == 100 &&
       !plan.close[1].isServo && plan.close[1].positionMm == 12.5f && plan.minUs == 400 && plan.maxUs == 2600);
    FailsafePlan none;
    ok("F5 a CONFIG without one is still valid", parse(R"({"t":"CONFIG","seq":5,"sensors":[]})", none) && none.n == 0);
    FailsafePlan x;
    ok("F6 a delay under 10 s is refused", !parse(with(R"({"closeAfterMs":9999,"close":[]})").c_str(), x));
    ok("F7 a delay over 10 min is refused", !parse(with(R"({"closeAfterMs":600001,"close":[]})").c_str(), x));
    ok("F8 a delay that is not whole ms is refused", !parse(with(R"({"closeAfterMs":30000.5,"close":[]})").c_str(), x));
    ok("F9 seven gates are refused", !parse(with(R"({"closeAfterMs":30000,"close":[{"drive":"servo","channel":0,"angle":90},{"drive":"servo","channel":1,"angle":90},{"drive":"servo","channel":2,"angle":90},{"drive":"servo","channel":3,"angle":90},{"drive":"servo","channel":4,"angle":90},{"drive":"servo","channel":5,"angle":90},{"drive":"servo","channel":6,"angle":90}]})").c_str(), x));
    ok("F10 an angle past 180 is refused", !parse(with(R"({"closeAfterMs":30000,"close":[{"drive":"servo","channel":0,"angle":181}]})").c_str(), x));
    ok("F11 a negative slider position is refused", !parse(with(R"({"closeAfterMs":30000,"close":[{"drive":"linear","channel":0,"positionMm":-1}]})").c_str(), x));
    ok("F12 an unknown drive is refused", !parse(with(R"({"closeAfterMs":30000,"close":[{"drive":"stepper","channel":0,"angle":90}]})").c_str(), x));
    ok("F13 half a pulse range is refused", !parse(with(R"({"closeAfterMs":30000,"minUs":400,"close":[]})").c_str(), x));
    const std::string stop = R"({"closeAfterMs":30000,"close":[],"stopCollector":{"sensorId":"dc","address":94,"data":14,"tickUs":270,"repeats":24}})";
    FailsafePlan sp;
    ok("F14 the collector board may carry a stop, with no gates", parse(with(stop).c_str(), sp) && sp.n == 0 && sp.armed());
    ok("F15 ...and the press rides it, resolved", sp.stop && std::string(sp.stopSensor) == "dc" && sp.stopAddress == 94 && sp.stopRepeats == 24);
    auto stopWith = [&](const char* field, const char* value) {
      std::string j = stop; const std::string key = std::string("\"") + field + "\":";
      size_t at = j.find(key) + key.size(); size_t end = j.find_first_of(",}", at);
      return j.substr(0, at) + value + j.substr(end);
    };
    ok("F16 a stop with no sensor is refused", !parse(with(stopWith("sensorId", "\"\"")).c_str(), x));
    ok("F17 an address past 255 is refused", !parse(with(stopWith("address", "256")).c_str(), x));
    ok("F18 data past 15 is refused", !parse(with(stopWith("data", "16")).c_str(), x));
    ok("F19 a tick outside the PRESS bounds is refused", !parse(with(stopWith("tickUs", "49")).c_str(), x));
    ok("F20 repeats outside the PRESS bounds are refused", !parse(with(stopWith("repeats", "61")).c_str(), x));

    // The timer — firmware-only (no JS node keeps one), so not a pair.
    FailsafeTimer t;
    t.setPlan(plan);
    ok("T1 never heard the brain: never due", !t.due(10000000));
    t.heard(1000);
    ok("T2 heard, quiet for 29.9 s: not due", !t.due(1000 + 29999));
    ok("T3 quiet for 30 s: due", t.due(1000 + 30000));
    ok("T4 ...once per silence", !t.due(1000 + 90000) && t.closed());
    t.heard(200000);
    ok("T5 heard again: re-armed, not closed", !t.closed() && !t.due(200000 + 1000));
    ok("T6 and due again after another 30 s of quiet", t.due(200000 + 30000));
    FailsafeTimer empty; empty.setPlan(none); empty.heard(1000);
    ok("T7 a board with no gates never fires", !empty.due(1000 + 600000));
  }

  // ── CONFIG / SENSE — the PAIR of nodelink.test.js's cases ────────────────
  //
  // Same rules, same order, same literal numbers as the JS side. The firmware
  // cannot import nodelink.js, so this file IS the agreement.
  {
    using namespace topo::nodelink;

    ok("kSenseRepeatMs matches SENSE_REPEAT_MS", kSenseRepeatMs == 5000);
    ok("kSenseStaleMs matches SENSE_STALE_MS", kSenseStaleMs == 15000);
    ok("stale is 3x the repeat", kSenseStaleMs / kSenseRepeatMs == 3);
    ok("kMaxSensorsPerNode matches MAX_SENSORS_PER_NODE", kMaxSensorsPerNode == 4);
    // Adding CONFIG/SENSE did NOT bump the version: both ends ignore a frame
    // type they don't know, so every old/new combination degrades safely and a
    // bump would force a flash of every board in the shop to buy nothing.
    ok("protocol version unchanged by CONFIG/SENSE", kVersion == 1);

    // STATE err — the PAIR of nodelink.test.js's "a move that ended without arriving" block, same order.
    // (Its last two cases, the refusals, are validateFrame's; the brain reads STATE without a validator — NodeSession.)
    {
      StaticJsonDocument<384> f;
      buildState(f.to<JsonObject>(), "man", "p2", false, "the slider could not find home");
      ok("a STATE may carry why the move failed", std::string(f["err"] | "") == "the slider could not find home");
      StaticJsonDocument<256> a;
      buildState(a.to<JsonObject>(), "man", "p2", false);
      ok("an arrival carries none", !a.containsKey("err"));
      StaticJsonDocument<256> m;
      buildState(m.to<JsonObject>(), "man", "p2", true, "nope");
      ok("a moving STATE never carries one", !m.containsKey("err"));
      StaticJsonDocument<512> l;
      buildState(l.to<JsonObject>(), "man", "p2", false, std::string(200, 'x').c_str());
      ok("err is capped at kMaxStateErrLen", kMaxStateErrLen == 120 && std::string(l["err"] | "").size() == 120);
    }
    // boot info — the PAIR of nodelink.test.js's "boot info" block, same order.
    {
      // 512, matching dustgate_node.cpp's reply document. At 384 — the size
      // that was enough before boot info — this FULLEST WELCOME (owner, clamp
      // and boot info together) overflowed and ArduinoJson dropped `rst`, the
      // last member, without a word. This test caught it on 2026-09-27.
      StaticJsonDocument<512> w;
      buildWelcome(w.to<JsonObject>(), "node-1", "xiao_c5", "1.0.0", 2, 0, "dustgate-shop", true, 1);
      addBootInfo(w.as<JsonObject>(), 12, "brownout");
      ok("a WELCOME may carry boot info", w.containsKey("upS") && w.containsKey("rst"));
      ok("upS is whole seconds", (w["upS"] | 0) == 12);
      ok("rst is carried", std::string(w["rst"] | "") == "brownout");
      ok("boot info does not displace the clamp", (w["caps"]["ct"] | 0) == 1);

      StaticJsonDocument<384> none;
      buildWelcome(none.to<JsonObject>(), "node-1", "xiao_c5", "1.0.0", 2, 0);
      ok("absent means unknown — nothing is written",
         !none.containsKey("upS") && !none.containsKey("rst"));

      StaticJsonDocument<384> longer;
      buildWelcome(longer.to<JsonObject>(), "node-1", "xiao_c5", "1.0.0", 2, 0);
      addBootInfo(longer.as<JsonObject>(), 1, "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx");
      ok("rst is capped at kMaxRstLen", kMaxRstLen == 16 &&
         std::string(longer["rst"] | "").size() == 16);
    }

    // caps.ct — the PAIR of nodelink.test.js's "a clamp is DECLARED" block.
    {
      // 384 for the same reason dustgate_node.cpp uses it: at 256 this document
      // overflows and ArduinoJson drops `caps.ct` without a word.
      StaticJsonDocument<384> w;
      buildWelcome(w.to<JsonObject>(), "node-1", "xiao_c5", "1.0.0", 4, 0, nullptr, true, 1);
      ok("a WELCOME may declare a clamp", (w["caps"]["ct"] | 0) == 1);

      StaticJsonDocument<384> none;
      buildWelcome(none.to<JsonObject>(), "node-1", "xiao_c5", "1.0.0", 4, 0);
      // OMITTED, not zeroed: absent already means none, so writing it would add
      // a field to every board's answer to repeat what silence said.
      ok("a board with no clamp omits the field", !none["caps"].containsKey("ct"));
      ok("...and reads back as none", (none["caps"]["ct"] | 0) == 0);
    }

    SensorSpec specs[kMaxSensorsPerNode];
    size_t n = 99;
    const char* err = nullptr;

    // A well-formed CONFIG.
    {
      StaticJsonDocument<512> d;
      deserializeJson(d, R"({"t":"CONFIG","seq":7,"sensors":[{"sensorId":"planer-ct","kind":"ct","channel":0}]})");
      ok("CONFIG parses", parseConfigFrame(d.as<JsonObjectConst>(), specs, kMaxSensorsPerNode, n, err),
         err ? err : "");
      ok("one sensor", n == 1);
      ok("sensorId is carried verbatim", std::string(specs[0].sensorId) == "planer-ct");
      ok("channel is carried", specs[0].channel == 0);
      // ZERO IS THE SENTINEL for "the primary said nothing, keep your own".
      // Asserted so that a future default of 0 on any of these — which would be
      // indistinguishable from silence — fails here instead of on a bench.
      ok("untuned reads as zero, meaning keep your own",
         specs[0].tripRatio == 0.0f && specs[0].minCounts == 0.0f && specs[0].clearRatio == 0.0f);
    }

    // ── CT TUNING (2026-09-17) — the numbers that used to force a node reflash.
    //
    // PAIRED with the CONFIG tuning cases in nodelink.test.js: same fields, same
    // bounds, same order. They have to agree or a primary sends frames its own
    // boards refuse — the failure mode this whole pair exists to catch.
    {
      StaticJsonDocument<512> d;
      deserializeJson(d, R"({"t":"CONFIG","seq":13,"sensors":[{"sensorId":"a","kind":"ct","channel":0,"tripRatio":3.5,"minCounts":12,"clearRatio":0.8}]})");
      ok("a tuned CONFIG parses", parseConfigFrame(d.as<JsonObjectConst>(), specs, kMaxSensorsPerNode, n, err),
         err ? err : "");
      ok("tripRatio is carried",  specs[0].tripRatio  > 3.49f && specs[0].tripRatio  < 3.51f);
      ok("minCounts is carried",  specs[0].minCounts  > 11.9f && specs[0].minCounts  < 12.1f);
      ok("clearRatio is carried", specs[0].clearRatio > 0.79f && specs[0].clearRatio < 0.81f);
    }

    // PER FIELD, not all or nothing: a primary that sends two of three is not an
    // error, and the untouched one must still read as "keep your own".
    {
      StaticJsonDocument<512> d;
      deserializeJson(d, R"({"t":"CONFIG","seq":14,"sensors":[{"sensorId":"a","kind":"ct","channel":0,"tripRatio":5}]})");
      ok("a partially tuned CONFIG parses",
         parseConfigFrame(d.as<JsonObjectConst>(), specs, kMaxSensorsPerNode, n, err), err ? err : "");
      ok("the sent field lands",       specs[0].tripRatio > 4.9f && specs[0].tripRatio < 5.1f);
      ok("and the silent ones do not", specs[0].minCounts == 0.0f && specs[0].clearRatio == 0.0f);
    }

    // Out of range is REFUSED, not clamped — whole frame, same as a bad kind.
    // Clamping would leave the primary believing it had retuned a board that
    // quietly did something else.
    {
      auto refuses = [&](const char* json) {
        StaticJsonDocument<512> d;
        deserializeJson(d, json);
        return !parseConfigFrame(d.as<JsonObjectConst>(), specs, kMaxSensorsPerNode, n, err);
      };
      // A ratio of 1 trips on the learned floor itself; below it, on nothing.
      ok("tripRatio at 1 is refused",
         refuses(R"({"t":"CONFIG","seq":1,"sensors":[{"sensorId":"a","kind":"ct","channel":0,"tripRatio":1}]})"));
      ok("tripRatio at 100 is refused",
         refuses(R"({"t":"CONFIG","seq":1,"sensors":[{"sensorId":"a","kind":"ct","channel":0,"tripRatio":100}]})"));
      // 4095 is full scale on a 12-bit ADC: a guard there can never be exceeded,
      // so the board goes deaf rather than merely insensitive.
      ok("minCounts at 0 is refused",
         refuses(R"({"t":"CONFIG","seq":1,"sensors":[{"sensorId":"a","kind":"ct","channel":0,"minCounts":0}]})"));
      ok("minCounts at full scale is refused",
         refuses(R"({"t":"CONFIG","seq":1,"sensors":[{"sensorId":"a","kind":"ct","channel":0,"minCounts":4095}]})"));
      // 1 is no hysteresis, the defect this was added to fix; above 1 releases
      // ABOVE the trip point, so a tool could never read as stopped.
      ok("clearRatio at 1 is refused",
         refuses(R"({"t":"CONFIG","seq":1,"sensors":[{"sensorId":"a","kind":"ct","channel":0,"clearRatio":1}]})"));
      ok("clearRatio above 1 is refused",
         refuses(R"({"t":"CONFIG","seq":1,"sensors":[{"sensorId":"a","kind":"ct","channel":0,"clearRatio":1.2}]})"));
      // TYPE FIRST, the same trap channel and positionMm already carry:
      // as<float>() on a string is 0, which here reads as "not sent" and would
      // silently ignore a value the primary believed it had set.
      ok("a non-numeric tuning is refused, not read as silence",
         refuses(R"({"t":"CONFIG","seq":1,"sensors":[{"sensorId":"a","kind":"ct","channel":0,"tripRatio":"4"}]})"));
    }

    // An EMPTY list is valid and means "report nothing" — the same state as a
    // board that has never been configured, so there is no third case.
    {
      StaticJsonDocument<256> d;
      deserializeJson(d, R"({"t":"CONFIG","seq":8,"sensors":[]})");
      ok("an empty sensor list parses", parseConfigFrame(d.as<JsonObjectConst>(), specs, kMaxSensorsPerNode, n, err));
      ok("and configures nothing", n == 0);
    }

    // ALL OR NOTHING: a bad entry rejects the whole frame. A half-applied
    // config would leave the primary believing in a sensor the board dropped.
    {
      StaticJsonDocument<512> d;
      deserializeJson(d, R"({"t":"CONFIG","seq":9,"sensors":[{"sensorId":"a","kind":"ct","channel":0},{"sensorId":"b","kind":"laser","channel":1}]})");
      n = 99;
      ok("an unknown kind rejects the WHOLE frame",
         !parseConfigFrame(d.as<JsonObjectConst>(), specs, kMaxSensorsPerNode, n, err));
      ok("and applies none of it", n == 99);
    }

    {
      StaticJsonDocument<512> d;
      deserializeJson(d, R"({"t":"CONFIG","seq":10,"sensors":[{"sensorId":"a","kind":"ct","channel":0},{"sensorId":"a","kind":"ct","channel":1}]})");
      ok("a duplicate sensorId is refused",
         !parseConfigFrame(d.as<JsonObjectConst>(), specs, kMaxSensorsPerNode, n, err));
    }

    // TYPE FIRST: as<int>() on a string yields 0, which is a real pad on every
    // board — the same trap positionMm fell into.
    {
      StaticJsonDocument<512> d;
      deserializeJson(d, R"({"t":"CONFIG","seq":11,"sensors":[{"sensorId":"a","kind":"ct","channel":"zero"}]})");
      ok("a non-numeric channel is refused, not read as pad 0",
         !parseConfigFrame(d.as<JsonObjectConst>(), specs, kMaxSensorsPerNode, n, err));
    }

    {
      StaticJsonDocument<768> d;
      deserializeJson(d, R"({"t":"CONFIG","seq":12,"sensors":[
        {"sensorId":"a","kind":"ct","channel":0},{"sensorId":"b","kind":"ct","channel":1},
        {"sensorId":"c","kind":"ct","channel":2},{"sensorId":"d","kind":"ct","channel":3},
        {"sensorId":"e","kind":"ct","channel":4}]})");
      ok("more sensors than the board holds is refused, not truncated",
         !parseConfigFrame(d.as<JsonObjectConst>(), specs, kMaxSensorsPerNode, n, err));
    }

    { StaticJsonDocument<256> d;
      deserializeJson(d, R"({"t":"SET","seq":1})");
      ok("a SET is not a CONFIG", !parseConfigFrame(d.as<JsonObjectConst>(), specs, kMaxSensorsPerNode, n, err)); }

    // SENSE: one bit, and `level` is a multiple of the trip point — diagnostic
    // only, omitted rather than zeroed when the board has no trip point.
    {
      StaticJsonDocument<256> d;
      buildSense(d.to<JsonObject>(), "planer-ct", true, 2.8f);
      ok("SENSE carries the bit", d["on"] == true);
      ok("and echoes the primary's id", std::string(d["sensorId"] | "") == "planer-ct");
      ok("and carries level when there is one", d.containsKey("level"));

      StaticJsonDocument<256> e;
      buildSense(e.to<JsonObject>(), "planer-ct", false);
      ok("level is OMITTED, not zeroed, when absent", !e.containsKey("level"));
      ok("an off frame is still a report, not silence", e["on"] == false);
    }

    // ── TELEMETRY (2026-09-17) — amps for a human to read.
    //
    // PAIRED with the SENSE telemetry cases in nodelink.test.js: same fields,
    // same omitted-not-zeroed rule, same order.
    {
      StaticJsonDocument<256> d;
      buildSense(d.to<JsonObject>(), "planer-ct", false, 0.26f, 0.21f, 0.20f, 0.80f);
      ok("amps rides the frame",   d.containsKey("amps"));
      ok("so does the baseline",   d.containsKey("floorA"));
      ok("and the trip point",     d.containsKey("tripA"));
      ok("a healthy board sends no fault", !d.containsKey("fault"));

      // THE CASE THAT MATTERS. 0 A is a real reading from an idle tool; "this
      // board has no floor" is not a reading at all. If absent were sent as
      // zero, a faulted board and a quiet one would look identical on a screen
      // — the same lie `reported` exists to prevent.
      StaticJsonDocument<256> e;
      buildSense(e.to<JsonObject>(), "planer-ct", false);
      ok("absent telemetry is omitted entirely",
         !e.containsKey("amps") && !e.containsKey("floorA") && !e.containsKey("tripA"));

      StaticJsonDocument<256> z;
      buildSense(z.to<JsonObject>(), "planer-ct", false, 0.0f, 0.0f, 0.0f, 0.0f);
      ok("but a genuine zero IS carried",
         z.containsKey("amps") && z.containsKey("floorA") && z.containsKey("tripA"));

      // A board that refused its floor: it says what it reads and offers no
      // baseline, because there is none. The fault IS the reason, not a flag
      // sitting beside a number that would be fiction.
      StaticJsonDocument<256> f2;
      buildSense(f2.to<JsonObject>(), "planer-ct", false, -1.0f, 2.2f, -1.0f, -1.0f, true);
      ok("a faulted clamp says so",        f2["fault"] == true);
      ok("reports what it reads",          f2.containsKey("amps"));
      ok("and offers no baseline at all",
         !f2.containsKey("floorA") && !f2.containsKey("tripA"));

      // The frame must still fit its buffer with everything present — the node
      // builds it in a StaticJsonDocument, and ArduinoJson drops members
      // SILENTLY on overflow. A dropped `on` is a tool that never opens a gate.
      StaticJsonDocument<256> full;
      buildSense(full.to<JsonObject>(), "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
                 true, 6.25f, 4.99f, 0.20f, 0.80f, true);
      ok("a full frame with a max-length id still fits 256",
         !full.overflowed() && full["on"] == true && full.containsKey("tripA"));
    }
  }



    // ── plug: a node polls a smart plug on the primary's behalf ───────────────
    // PAIR: nodelink.test.js's "plugs" block — same cases, same order, same literals.
    {
      using namespace topo::nodelink;
      auto parse = [&](const char* json, size_t* nOut = nullptr, SensorSpec* specs = nullptr) {
        StaticJsonDocument<1024> d;
        if (deserializeJson(d, json)) return false;
        SensorSpec local[kMaxSensorsPerNode]; size_t n = 0; const char* e = nullptr;
        SensorSpec* dst = specs ? specs : local;
        const bool r = parseConfigFrame(d.as<JsonObjectConst>(), dst, kMaxSensorsPerNode, n, e);
        if (nOut) *nOut = n;
        return r;
      };
      const char* plugJ = "{\"sensorId\":\"saw\",\"kind\":\"plug\",\"ip\":\"192.168.86.40\",\"plug\":\"tasmota\",\"thresholdW\":25}";
      auto cfg = [&](const std::string& sensors) { return "{\"t\":\"CONFIG\",\"seq\":1,\"sensors\":[" + sensors + "]}"; };
      SensorSpec sp[kMaxSensorsPerNode]; size_t n = 0;
      ok("a plug sensor parses", parse(cfg(plugJ).c_str(), &n, sp) && n == 1 && sp[0].isPlug &&
         std::string(sp[0].ip) == "192.168.86.40" && sp[0].plugTasmota && sp[0].thresholdW == 25.0f);
      const std::string ctJ = "{\"sensorId\":\"planer\",\"kind\":\"ct\",\"channel\":0}";
      ok("a plug and a clamp share one CONFIG",
         parse(cfg(ctJ + "," + plugJ).c_str(), &n, sp) && n == 2 && !sp[0].isPlug && sp[1].isPlug);
      ok("the bounds", kMaxPlugThresholdW == 10000.0f && kMaxPlugWatts == 20000.0f && kMaxPlugIpLen == 15);
      auto badPlug = [&](const std::string& ip, const std::string& kind, const std::string& th) {
        return !parse(cfg("{\"sensorId\":\"saw\",\"kind\":\"plug\",\"ip\":\"" + ip + "\",\"plug\":\"" + kind +
                          "\",\"thresholdW\":" + th + "}").c_str());
      };
      ok("a hostname is not an ip",           badPlug("saw.local", "tasmota", "25"));
      ok("an unknown protocol is refused",    badPlug("192.168.86.40", "kasa", "25"));
      ok("a zero threshold is refused",       badPlug("192.168.86.40", "tasmota", "0"));
      ok("a threshold past the bound is refused", badPlug("192.168.86.40", "tasmota", "10001"));
      ok("a threshold AT the bound is fine",  !badPlug("192.168.86.40", "tasmota", "10000"));
      StaticJsonDocument<256> w;
      buildSense(w.to<JsonObject>(), "saw", true, -1, -1, -1, -1, false, 412.5f, true);
      ok("a plug reading carries watts", (w["watts"] | -1.0f) == 412.5f);
      ok("and says it is a plug", w["plug"] == true);
      StaticJsonDocument<256> c2;
      buildSense(c2.to<JsonObject>(), "planer", true, 2.1f);
      ok("a clamp reading carries none", !c2.containsKey("watts"));
      ok("a clamp report is not marked", !c2.containsKey("plug"));
      StaticJsonDocument<256> un;
      buildSense(un.to<JsonObject>(), "saw", false, -1, -1, -1, -1, true, -1.0f, true);
      ok("an unreachable plug is a fault, still marked a plug", un["fault"] == true && un["plug"] == true && !un.containsKey("watts"));
      StaticJsonDocument<512> wl;
      buildWelcome(wl.to<JsonObject>(), "n1", "xiao_c5", "x", 1, 0, nullptr, true, 0, true);
      ok("a WELCOME may say the board polls plugs", (wl["caps"]["plug"] | 0) == 1);
      StaticJsonDocument<512> wl2;
      buildWelcome(wl2.to<JsonObject>(), "n1", "xiao_c5", "x", 1, 0);
      ok("absent means no - an old board stays brain-polled", !wl2["caps"].containsKey("plug"));
    }


    // ── a plug polled by the NODE that controls its tool (2026-10-03) ─────────
    // The primary half: the layout becomes plug specs for the owning board only
    // when that board SAID it can, the reading becomes the machine's watts, and
    // absent / stale / faulted reads as off and unreachable.
    {
      const char* plugDoc = R"({"schemaVersion":2,"name":"p",
        "controllers":[{"id":"primary","role":"primary"},{"id":"nodeA","role":"secondary"}],
        "systems":[{"id":"s1","name":"s","elements":[
          {"id":"dc","type":"collector"},{"id":"gA","type":"selector","controllerId":"nodeA","kind":"servoGate"},
          {"id":"gP","type":"selector","controllerId":"primary","kind":"servoGate"},
          {"id":"tA","type":"tool","machineId":"mA"},{"id":"tP","type":"tool","machineId":"mP"}],
          "ducts":[{"child":"gA","parent":"dc"},{"child":"gP","parent":"dc"},
                   {"child":"tA","parent":"gA","parentBranch":"b1"},{"child":"tP","parent":"gP","parentBranch":"b1"}]}],
        "machines":[{"id":"mA","sensor":{"outlet":{"ip":"192.168.86.40","kind":"tasmota","thresholdW":25}}},
                    {"id":"mP","sensor":{"outlet":{"ip":"192.168.86.41","kind":"shelly","thresholdW":10}}}]})";
      {
        StubBus local, node; node.canPollPlugs = true;
        topo::NodeBus nb; topo::TopologyRuntime rt;
        nb.setLocal(&local, "primary"); nb.registerRemote("nodeA", &node);
        rt.begin(&nb);
        std::string err;
        ok("adopt a layout with a node-owned plug", rt.adopt(plugDoc, strlen(plugDoc), err), err);
        ok("the owning board that can poll is handed the plug",
           joined(node.sensorCfg) == "mA=tasmota@192.168.86.40>=25", joined(node.sensorCfg));
        ok("the brain's own plug is NOT sent to anyone", joined(local.sensorCfg).empty(), joined(local.sensorCfg));
        topo::TopologyRuntime::NodePlugReading r;
        ok("the runtime knows mA is node-polled and mP is not",
           rt.nodePlug("mA", r) && !rt.nodePlug("mP", r));
        rt.update(1000);
        ok("nothing reported yet: unreachable, 0 W", rt.nodePlug("mA", r) && !r.reachable && r.watts == 0.0f);
        node.plugReads["mA"] = { 412.5f, false, 1000 };
        rt.update(1500);
        ok("a report becomes the reading", rt.nodePlug("mA", r) && r.reachable && r.watts == 412.5f);
        DynamicJsonDocument st(8192);
        rt.writeStatus(st.to<JsonObject>());
        ok("...and drives the tool active", st["tools"]["mA"]["active"] == true);
        node.plugReads["mA"] = { 0.0f, true, 2000 };
        rt.update(2500);
        ok("a plug the node cannot reach reads unreachable", rt.nodePlug("mA", r) && !r.reachable && r.watts == 0.0f);
        node.plugReads["mA"] = { 90.0f, false, 3000 };
        rt.update(3000 + topo::nodelink::kSenseStaleMs + 1);
        ok("a stale report reads unreachable too", rt.nodePlug("mA", r) && !r.reachable);
      }
      {
        // An older node: it never said it can, so its plug stays with the brain
        // rather than a CONFIG it would refuse whole.
        StubBus local, node; node.canPollPlugs = false;
        topo::NodeBus nb; topo::TopologyRuntime rt;
        nb.setLocal(&local, "primary"); nb.registerRemote("nodeA", &node);
        rt.begin(&nb);
        std::string err;
        rt.adopt(plugDoc, strlen(plugDoc), err);
        topo::TopologyRuntime::NodePlugReading r;
        ok("a board that cannot poll plugs is sent none", joined(node.sensorCfg).empty(), joined(node.sensorCfg));
        ok("and its plug stays brain-polled", !rt.nodePlug("mA", r));
        // ...until it comes up and says it can: the layout is re-pushed.
        node.canPollPlugs = true;
        rt.update(1000);
        ok("capability arriving later re-pushes the config",
           joined(node.sensorCfg) == "mA=tasmota@192.168.86.40>=25", joined(node.sensorCfg));
        ok("and the plug is now node-polled", rt.nodePlug("mA", r));
      }
    }

    // ── ota: a node is told to pull an image, and reports how it went ─────────
    // PAIR: nodelink.test.js's "ota" block — same cases, same order, same literals.
    {
      using namespace topo::nodelink;
      const char* md5 = "0123456789abcdef0123456789abcdef";
      StaticJsonDocument<256> d;
      buildOta(d.to<JsonObject>(), 7, "/node-pwm.bin", 1302295, md5, "3b738a5 1003-1200");
      OtaOrder o; const char* err = nullptr;
      ok("a well-formed OTA parses", parseOtaFrame(d.as<JsonObjectConst>(), o, err));
      ok("and keeps what it was told", o.seq == 7 && o.size == 1302295 &&
         std::string(o.path) == "/node-pwm.bin" && std::string(o.md5) == md5);
      ok("the path bound",             kMaxOtaPath == 48);
      ok("the smallest image",         kMinOtaBytes == 102400);
      ok("the largest image is the slot", kMaxOtaBytes == 0x1E0000);

      auto refused = [&](uint32_t seq, const std::string& path, uint32_t size, const std::string& m) {
        StaticJsonDocument<256> x;
        buildOta(x.to<JsonObject>(), seq, path.c_str(), size, m.c_str(), "x");
        OtaOrder oo; const char* e = nullptr;
        return !parseOtaFrame(x.as<JsonObjectConst>(), oo, e);
      };
      ok("a relative path is refused",        refused(1, "node.bin", 1302295, md5));
      ok("a path past the bound is refused",  refused(1, "/" + std::string(48, 'a'), 1302295, md5));
      ok("a path AT the bound is fine",       !refused(1, "/" + std::string(47, 'a'), 1302295, md5));
      ok("an image that is not an image (a 404 page) is refused", refused(1, "/n.bin", 102399, md5));
      ok("an image bigger than the slot is refused",               refused(1, "/n.bin", 0x1E0001, md5));
      ok("a short md5 is refused",            refused(1, "/n.bin", 1302295, std::string(md5).substr(1)));
      ok("an upper-case md5 is refused (one spelling on the wire)",
         refused(1, "/n.bin", 1302295, "0123456789ABCDEF0123456789ABCDEF"));

      StaticJsonDocument<96> st;
      buildOtaState(st.to<JsonObject>(), "progress", 42);
      ok("progress carries a percentage", (st["pct"] | -1) == 42);
      StaticJsonDocument<96> st2;
      buildOtaState(st2.to<JsonObject>(), "progress", 140);
      ok("a percentage is clamped", (st2["pct"] | -1) == 100);
      StaticJsonDocument<256> st3;
      buildOtaState(st3.to<JsonObject>(), "fail", -1, "no room");
      ok("fail carries a sentence", std::string(st3["err"] | "") == "no room" && !st3.containsKey("pct"));
      StaticJsonDocument<320> st4;
      buildOtaState(st4.to<JsonObject>(), "fail", -1, std::string(100, 'x').c_str());
      ok("a long reason is cut to 64", std::string(st4["err"] | "").size() == 64);
    }

    // ── join: a node dials its primary (JOIN, REFUSE, WHERE, caps.join) ───────
    // PAIR: nodelink.test.js's "node-initiated links" block — same cases, same order.
    {
      using namespace topo::nodelink;
      StaticJsonDocument<128> j;
      buildJoin(j.to<JsonObject>(), "dustgate-planer");
      ok("a JOIN carries the node and the version",
         std::string(j["t"] | "") == "JOIN" && std::string(j["nodeId"] | "") == "dustgate-planer" && (j["v"] | 0) == 1);
      ok("the address bound", kMaxWhereIpLen == 15);
      ok("the beacon port", kBeaconPort == 41234);
      ok("REFUSE not-paired is a reason",  isRefuseReason("not-paired"));
      ok("REFUSE duplicate is a reason",   isRefuseReason("duplicate"));
      ok("REFUSE busy is a reason",        isRefuseReason("busy"));
      ok("a reason nobody defined is refused", !isRefuseReason("go-away"));

      auto whereOk = [&](const char* ip, int port, const char* pid = "dustgate") {
        StaticJsonDocument<192> w;
        buildWhere(w.to<JsonObject>(), pid, ip, port);
        WhereOrder o; const char* e = nullptr;
        return parseWhereFrame(w.as<JsonObjectConst>(), o, e);
      };
      ok("a WHERE parses",                          whereOk("192.168.86.46", 80));
      ok("a name where an address belongs is refused", !whereOk("dustgate.local", 80));
      ok("a port of 0 is refused",                  !whereOk("192.168.86.46", 0));
      ok("a port past 65535 is refused",            !whereOk("192.168.86.46", 65536));
      ok("a WHERE with no primary is refused",      !whereOk("192.168.86.46", 80, ""));

      StaticJsonDocument<512> w0;
      buildWelcome(w0.to<JsonObject>(), "n", "b", "f", 2, 0);
      ok("a board that says nothing is not dialling in", !w0["caps"].containsKey("join"));
      StaticJsonDocument<512> w1;
      buildWelcome(w1.to<JsonObject>(), "n", "b", "f", 2, 0, nullptr, true, 0, false, true);
      ok("caps.join 1 means it dials in", (w1["caps"]["join"] | 0) == 1);
      ok("JOIN did not bump the version", kVersion == 1);
    }

    // ── collector node: PRESS, a bin sensor, caps.rf, caps.bin ────────────────
    // PAIR: nodelink.test.js's "the collector's jobs on a node" block — same cases, same order.
    {
      using namespace topo::nodelink;
      StaticJsonDocument<192> pd;
      buildPress(pd.to<JsonObject>(), 7, 94, 14, 270, 24);
      PressOrder po; const char* pe = nullptr;
      ok("a PRESS parses", parsePressFrame(pd.as<JsonObjectConst>(), po, pe));
      ok("and keeps what it was told", po.seq == 7 && po.address == 94 && po.data == 14 && po.tickUs == 270 && po.repeats == 24);
      ok("the smallest tick",   kMinRfTickUs == 50);
      ok("the largest tick",    kMaxRfTickUs == 1000);
      ok("the most repeats",    kMaxRfRepeats == 60);
      auto pressOk = [&](uint32_t a, uint32_t d, uint32_t t, uint32_t r) {
        StaticJsonDocument<192> x;
        buildPress(x.to<JsonObject>(), 1, 0, 0, t, r);
        x["address"] = a; x["data"] = d;     // set raw, so an out-of-range value is not truncated by the builder
        PressOrder o; const char* e = nullptr;
        return parsePressFrame(x.as<JsonObjectConst>(), o, e);
      };
      ok("an address past 8 bits is refused",        !pressOk(256, 14, 270, 24));
      ok("data past 4 bits is refused",              !pressOk(94, 16, 270, 24));
      ok("a tick under the floor is refused",        !pressOk(94, 14, 49, 24));
      ok("a tick over the ceiling is refused",       !pressOk(94, 14, 1001, 24));
      ok("a tick AT the floor is fine",               pressOk(94, 14, 50, 24));
      ok("zero repeats is refused",                  !pressOk(94, 14, 270, 0));
      ok("more repeats than the bound is refused",   !pressOk(94, 14, 270, 61));
      ok("repeats AT the bound is fine",              pressOk(94, 14, 270, 60));

      SensorSpec bs[kMaxSensorsPerNode]; size_t bn = 0; const char* be = nullptr;
      {
        StaticJsonDocument<512> d;
        deserializeJson(d, R"({"t":"CONFIG","seq":1,"sensors":[{"sensorId":"bin:sys","kind":"bin","invert":true}]})");
        ok("a bin sensor parses", parseConfigFrame(d.as<JsonObjectConst>(), bs, kMaxSensorsPerNode, bn, be) && bn == 1 && bs[0].isBin && bs[0].binInvert);
      }
      {
        StaticJsonDocument<512> d;
        deserializeJson(d, R"({"t":"CONFIG","seq":1,"sensors":[{"sensorId":"bin:sys","kind":"bin"}]})");
        ok("a bin sensor needs no invert (and defaults to the optocoupler's sense)",
           parseConfigFrame(d.as<JsonObjectConst>(), bs, kMaxSensorsPerNode, bn, be) && bs[0].isBin && bs[0].binInvert);
      }
      {
        StaticJsonDocument<512> d;
        deserializeJson(d, R"({"t":"CONFIG","seq":1,"sensors":[{"sensorId":"b","kind":"bin","invert":1}]})");
        ok("invert must be a boolean", !parseConfigFrame(d.as<JsonObjectConst>(), bs, kMaxSensorsPerNode, bn, be));
      }
      {
        StaticJsonDocument<512> d;
        deserializeJson(d, R"({"t":"CONFIG","seq":1,"sensors":[{"sensorId":"bin:sys","kind":"bin","invert":false}]})");
        parseConfigFrame(d.as<JsonObjectConst>(), bs, kMaxSensorsPerNode, bn, be);
        ok("a bin sensor keeps its invert", bs[0].isBin && !bs[0].binInvert);
      }

      StaticJsonDocument<512> w0;
      buildWelcome(w0.to<JsonObject>(), "n", "b", "f", 2, 0);
      ok("a board that says nothing has no transmitter", !w0["caps"].containsKey("rf"));
      ok("and no bin pad", !w0["caps"].containsKey("bin"));
      StaticJsonDocument<512> w1;
      buildWelcome(w1.to<JsonObject>(), "n", "b", "f", 2, 0, nullptr, true, 0, false, false, true, true);
      ok("caps.rf 1 means a transmitter", (w1["caps"]["rf"] | 0) == 1);
      ok("caps.bin 1 means a bin pad",    (w1["caps"]["bin"] | 0) == 1);
      ok("PRESS did not bump the version", kVersion == 1);
    }

    // ── collector node: the runtime sends a bin sensor to a board that has the pad,
    // reads it back, and a RemoteRfPresser keys a node's transmitter ──────────────
    {
      const char* binDoc = R"({"schemaVersion":2,
        "controllers":[{"id":"primary","role":"primary"},{"id":"nodeC","role":"secondary"}],
        "systems":[{"id":"s1","name":"s","elements":[
          {"id":"dc","type":"collector","controllerId":"nodeC","bin":{"sensor":{"kind":"threshold","invert":false}}},
          {"id":"g","type":"selector","controllerId":"primary","kind":"servoGate"},
          {"id":"t","type":"tool","machineId":"m"}],
          "ducts":[{"child":"g","parent":"dc"},{"child":"t","parent":"g","parentBranch":"b1"}]}],
        "machines":[{"id":"m"}]})";
      {
        StubBus local, node; node.canBin = true;
        topo::NodeBus nb; topo::TopologyRuntime rt;
        nb.setLocal(&local, "primary"); nb.registerRemote("nodeC", &node);
        rt.begin(&nb);
        std::string err;
        ok("adopt a layout whose bin sensor names a node", rt.adopt(binDoc, strlen(binDoc), err), err);
        ok("a board that has the pad is sent the bin sensor, with its own invert",
           joined(node.sensorCfg) == "bin:s1=bin/inv0", joined(node.sensorCfg));
        ok("the primary's own pin is never sent to anyone", joined(local.sensorCfg).empty(), joined(local.sensorCfg));
        DynamicJsonDocument st0(4096);
        rt.update(1000);
        rt.writeStatus(st0.to<JsonObject>());
        ok("nothing reported yet: the status says nothing about the bin", !st0["systems"]["s1"].containsKey("bin"));
        node.senses["bin:s1"] = { true, 1000 };
        rt.update(1500);
        DynamicJsonDocument st1(4096);
        rt.writeStatus(st1.to<JsonObject>());
        ok("a report becomes the bin verdict", st1["systems"]["s1"]["bin"]["full"] == true);
        node.senses["bin:s1"] = { false, 2000 };
        rt.update(2500);
        DynamicJsonDocument st2(4096);
        rt.writeStatus(st2.to<JsonObject>());
        ok("and follows it back down", st2["systems"]["s1"]["bin"]["full"] == false);
        // A report that has gone stale does not move the verdict.
        node.senses["bin:s1"] = { true, 2000 };
        rt.update(2000 + topo::nodelink::kSenseStaleMs + 1000);
        DynamicJsonDocument st3(4096);
        rt.writeStatus(st3.to<JsonObject>());
        ok("a stale report leaves the last verdict alone", st3["systems"]["s1"]["bin"]["full"] == false);
      }
      {
        StubBus local, node;   // canBin false: a board that predates the pad
        topo::NodeBus nb; topo::TopologyRuntime rt;
        nb.setLocal(&local, "primary"); nb.registerRemote("nodeC", &node);
        rt.begin(&nb);
        std::string err;
        rt.adopt(binDoc, strlen(binDoc), err);
        ok("a board that did not say it has the pad is not sent a bin sensor", joined(node.sensorCfg).empty(), joined(node.sensorCfg));
      }
      {
        StubBus local, node; node.canRf = true;
        topo::NodeBus nb;
        nb.setLocal(&local, "primary"); nb.registerRemote("nodeC", &node);
        topo::RemoteRfPresser p(&nb, "nodeC", 94, 14, 270, 24);
        ok("a remote presser says it is RF", std::string(p.kind()) == "rf");
        ok("press hands the frame to a linked board with a transmitter", p.press());
        ok("and carries the address, data, tick and repeats it was built with",
           node.presses.size() == 1 && node.presses[0].address == 94 && node.presses[0].data == 14 &&
           node.presses[0].tickUs == 270 && node.presses[0].repeats == 24);
        node.up = false;
        ok("an offline board cannot be pressed", !p.press() && node.presses.size() == 1);
        node.up = true; node.canRf = false;
        ok("a board with no transmitter cannot be pressed", !p.press());
        topo::RemoteRfPresser unknown(&nb, "nodeNobody");
        ok("a board nobody paired cannot be pressed", !unknown.press());
        topo::RemoteRfPresser dflt(&nb, "nodeC");
        node.canRf = true;
        dflt.press();
        ok("the defaults are the measured Rockler numbers",
           node.presses.size() == 2 && node.presses[1].address == 0b01011110 && node.presses[1].data == 0b1110 &&
           node.presses[1].tickUs == 270 && node.presses[1].repeats == 24);
      }
    }

    // ── fail closed (D-85): the runtime gives each node the plan to close its own gates ──────────
    {
      std::string doc = twoGatesJson;
      DynamicJsonDocument d(8192); deserializeJson(d, doc);
      for (JsonObject e : d["systems"][0]["elements"].as<JsonArray>())
        if (std::string(e["type"] | "") == "selector") e["controllerId"] = "nodeF";
      JsonObject nf = d["controllers"].as<JsonArray>().createNestedObject(); nf["id"] = "nodeF"; nf["role"] = "secondary";
      std::string onNode; serializeJson(d, onNode);
      StubBus local, node;
      topo::NodeBus nb; topo::TopologyRuntime rt;
      nb.setLocal(&local, "primary"); nb.registerRemote("nodeF", &node);
      rt.begin(&nb);
      std::string err;
      ok("FS1 adopt twoGates with both gates on a node", rt.adopt(onNode.c_str(), onNode.size(), err), err);
      ok("FS2 the node is sent the 30 s default and both gates' closed angles",
         node.failsafeCfg == "30000|0@100,1@100", node.failsafeCfg);
      ok("FS3 the brain's own board is sent no plan", local.failsafeCfg.empty(), local.failsafeCfg);
      d["failsafe"]["closeAfterMs"] = 45000;
      std::string tuned; serializeJson(d, tuned);
      ok("FS4 a layout's own delay is what the node is sent",
         rt.adopt(tuned.c_str(), tuned.size(), err) && node.failsafeCfg.rfind("45000|", 0) == 0, node.failsafeCfg);
      d["failsafe"]["closeAfterMs"] = 5;
      std::string silly; serializeJson(d, silly);
      ok("FS5 an out-of-bounds delay falls back to the default",
         rt.adopt(silly.c_str(), silly.size(), err) && node.failsafeCfg.rfind("30000|", 0) == 0, node.failsafeCfg);
    }

    // ── the largest frames a node is sent fit the node's parse document (kNodeFrameDoc) ───────────
    {
      using namespace topo::nodelink;
      DynamicJsonDocument d(8192);
      JsonObject f = d.to<JsonObject>();
      f["t"] = "CONFIG"; f["seq"] = 4294967295u;
      JsonArray sens = f.createNestedArray("sensors");
      const std::string longId(kMaxSensorIdLen - 1, 'x');
      for (size_t i = 0; i < kMaxSensorsPerNode; i++) {
        JsonObject o = sens.createNestedObject();
        o["sensorId"] = longId + std::to_string(i).substr(0, 0); o["kind"] = "plug"; o["ip"] = "192.168.100.200";
        o["plug"] = "tasmota"; o["thresholdW"] = 12345.5f;
      }
      JsonObject fs = f.createNestedObject("failsafe");
      fs["closeAfterMs"] = 600000; fs["minUs"] = 2800; fs["maxUs"] = 2800;
      JsonArray cl = fs.createNestedArray("close");
      for (size_t i = 0; i < kMaxFailsafeGates; i++) {
        JsonObject c = cl.createNestedObject(); c["drive"] = "servo"; c["channel"] = 15; c["angle"] = 180; c["holdAtRest"] = true;
      }
      JsonObject sc = fs.createNestedObject("stopCollector");
      sc["sensorId"] = longId; sc["address"] = 255; sc["data"] = 15; sc["tickUs"] = 1000; sc["repeats"] = 60;
      std::string wire; serializeJson(d, wire);
      DynamicJsonDocument node(kNodeFrameDoc);
      ok("the largest CONFIG fits the node's parse document", !deserializeJson(node, wire), std::to_string(wire.size()) + " bytes");
      DynamicJsonDocument a(512); AlertLight l; l.bin = true; l.suction = true; l.r = 255; l.g = 255; l.b = 255; l.blink = true;
      buildAlert(a.to<JsonObject>(), l);
      std::string aw; serializeJson(a, aw);
      DynamicJsonDocument node2(kNodeFrameDoc);
      ok("...and so does the largest ALERT", !deserializeJson(node2, aw));
    }

    // ── the status lights (D-86): what each board's lights say ─────────────────────────────────
    {
      DynamicJsonDocument d(8192); deserializeJson(d, twoGatesJson);
      for (JsonObject e : d["systems"][0]["elements"].as<JsonArray>()) {
        const std::string id = e["id"] | "";
        if (id == "gate1") e["controllerId"] = "nodeA";
        if (id == "gate2") e["controllerId"] = "nodeB";
        if (id == "dc")    e["controllerId"] = "nodeC";
      }
      for (const char* id : {"nodeA", "nodeB", "nodeC"}) {
        JsonObject c = d["controllers"].as<JsonArray>().createNestedObject(); c["id"] = id; c["role"] = "secondary";
      }
      std::string shop; serializeJson(d, shop);
      StubBus local, A, B, C; topo::NodeBus nb; topo::TopologyRuntime rt;
      nb.setLocal(&local, "primary"); nb.registerRemote("nodeA", &A); nb.registerRemote("nodeB", &B); nb.registerRemote("nodeC", &C);
      rt.begin(&nb);
      std::string err;
      ok("L0 adopt twoGates with its collector on nodeC", rt.adopt(shop.c_str(), shop.size(), err), err);
      auto la = rt.boardLight("nodeA", false), lc = rt.boardLight("nodeC", false);
      ok("L1 idle: no suction anywhere, and the shop light is off",
         !la.suction && !lc.suction && lc.r == 0 && lc.g == 0 && lc.b == 0 && !lc.blink);
      ok("L2 every board is sent the shop light, not only the collector's", la.r == 0 && la.g == 0 && !la.blink);
      rt.setMachinePower("toolX", 200);
      for (uint32_t t = 1000; t <= 5000; t += 500) { rt.update(t); A.settle(); B.settle(); C.settle(); }
      la = rt.boardLight("nodeA", false); auto lb = rt.boardLight("nodeB", false); lc = rt.boardLight("nodeC", false);
      ok("L3 toolX runs: nodeA has the suction (its gate is open), nodeB does not", la.suction && !lb.suction);
      ok("L4 ...the collector's own board has it too", lc.suction);
      ok("L5 ...and the shop light is green", lc.g == topo::TopologyRuntime::kShopLevel && lc.r == 0 && !lc.blink);
      lc = rt.boardLight("nodeC", true);
      ok("L6 the shop needs a person, collector running: amber, blinking", lc.r == topo::TopologyRuntime::kShopLevel && lc.g == lc.r / 3 && lc.blink);
      rt.setBinFull("system-1", true);
      la = rt.boardLight("nodeA", true); lb = rt.boardLight("nodeB", false); lc = rt.boardLight("nodeC", true);
      ok("L7 a full bin: every board on the system blinks red", la.bin && lb.bin && lc.bin);
      ok("L8 ...and the shop light is red, blinking while the collector runs", lc.r == topo::TopologyRuntime::kShopLevel && lc.g == 0 && lc.blink);
      rt.setMachinePower("toolX", 0);
      for (uint32_t t = 6000; t <= 6000 + topo::kDefaultCollectorOffDelayMs + 2000; t += 500) { rt.update(t); A.settle(); B.settle(); C.settle(); }
      lc = rt.boardLight("nodeC", true);
      ok("L9 the collector idle, the bin still full: red, SOLID", !rt.collectorOn() && lc.bin && lc.r == topo::TopologyRuntime::kShopLevel && !lc.blink);
      rt.setBinFull("system-1", false);
      lc = rt.boardLight("nodeC", true);
      ok("L10 idle, the shop needs a person: amber, SOLID", lc.r == topo::TopologyRuntime::kShopLevel && lc.g == lc.r / 3 && !lc.blink);
    }

    // ── fail closed, piece 4: the collector's board is told to stop the blower with the brain gone ──
    {
      const char* dcDoc = R"({"schemaVersion":2,
        "controllers":[{"id":"primary","role":"primary"},{"id":"nodeC","role":"secondary"},{"id":"nodeG","role":"secondary"}],
        "systems":[{"id":"s1","name":"s","elements":[
          {"id":"dc","type":"collector","controllerId":"nodeC","control":{"rf":{"address":94,"data":14}},"sensor":{"ct":{"channel":0}}},
          {"id":"g","type":"selector","controllerId":"nodeG","kind":"servoGate",
           "states":[{"id":"open","isClosed":false,"offsetDeg":0},{"id":"closed","isClosed":true,"offsetDeg":90}],
           "branches":[{"id":"b1","opensState":"open","role":"tool"}],"servo":{"channel":0,"referenceAngle":10}},
          {"id":"t","type":"tool","machineId":"m"}],
          "ducts":[{"child":"g","parent":"dc"},{"child":"t","parent":"g","parentBranch":"b1"}]}],
        "machines":[{"id":"m"}]})";
      StubBus local, C, G; topo::NodeBus nb; topo::TopologyRuntime rt;
      nb.setLocal(&local, "primary"); nb.registerRemote("nodeC", &C); nb.registerRemote("nodeG", &G);
      rt.begin(&nb);
      std::string err;
      ok("FS6 adopt a collector whose remote and clamp are on its own board", rt.adopt(dcDoc, strlen(dcDoc), err), err);
      ok("FS7 that board is told to stop the blower, judged by its clamp, with the remote's numbers",
         C.failsafeCfg == "30000||stop:dc@94/14", C.failsafeCfg);
      ok("FS8 the gate board is told only to close its gate", G.failsafeCfg == "30000|0@100", G.failsafeCfg);
    }

    // ── fail closed, the brain's half (D-85): a board that loses its link ──────────────────────
    // twoGates with gate1 (toolX) on nodeA and gate2 (toolY) on nodeB. The clock is driven: the default 30 s delay, which
    // the brain believes 6 s early (kPongTimeoutMs) so it never trusts a gate the node has already shut.
    {
      DynamicJsonDocument d(8192); deserializeJson(d, twoGatesJson);
      for (JsonObject e : d["systems"][0]["elements"].as<JsonArray>()) {
        if (std::string(e["id"] | "") == "gate1") e["controllerId"] = "nodeA";
        if (std::string(e["id"] | "") == "gate2") e["controllerId"] = "nodeB";
      }
      for (const char* id : {"nodeA", "nodeB"}) {
        JsonObject c = d["controllers"].as<JsonArray>().createNestedObject(); c["id"] = id; c["role"] = "secondary";
      }
      std::string shop; serializeJson(d, shop);
      auto gateState = [](topo::TopologyRuntime& rt, const char* id) {
        DynamicJsonDocument st(8192); rt.writeStatus(st.to<JsonObject>());
        return std::string(st["actuators"][id] | "?");
      };
      auto run = [](topo::TopologyRuntime& rt, std::vector<StubBus*> buses, uint32_t from, uint32_t to) {
        for (uint32_t t = from; t <= to; t += 500) { rt.update(t); for (StubBus* b : buses) b->settle(); }
      };
      const uint32_t presume = topo::nodelink::kDefaultFailsafeCloseMs - topo::nodelink::kPongTimeoutMs;

      {
        StubBus local, A, B; topo::NodeBus nb; topo::TopologyRuntime rt;
        nb.setLocal(&local, "primary"); nb.registerRemote("nodeA", &A); nb.registerRemote("nodeB", &B);
        rt.begin(&nb);
        std::string err;
        ok("FC0 adopt twoGates across two nodes", rt.adopt(shop.c_str(), shop.size(), err), err);
        rt.setMachinePower("toolX", 200);
        run(rt, {&A, &B}, 1000, 5000);
        ok("FC1 toolX on: gate1 open on nodeA, collector running", gateState(rt, "gate1") == "open" && rt.collectorOn());
        A.up = false; B.log.clear();
        run(rt, {&A, &B}, 5500, 8000);
        ok("FC2 nodeA lost: the collector keeps running in the grace (its gate is still open)", rt.collectorOn());
        ok("FC3 ...and a gate the brain can see is opened on nodeB at once", joined(B.log) == "gate2->open", joined(B.log));
        run(rt, {&A, &B}, 8500, 5500 + presume - 1000);
        ok("FC4 gate1 is still believed open before the node will have closed it", gateState(rt, "gate1") == "open");
        run(rt, {&A, &B}, 5500 + presume, 5500 + presume + 2000);
        ok("FC5 then believed closed", gateState(rt, "gate1") == "closed");
        ok("FC6 ...and the collector runs on nodeB's gate", rt.collectorOn() && gateState(rt, "gate2") == "open");
        A.up = true; A.log.clear(); B.log.clear();
        run(rt, {&A, &B}, 40000, 45000);
        ok("FC7 nodeA back: its gate is sent where it belongs", A.log.size() >= 1 && A.log.back() == "gate1->open", joined(A.log));
        ok("FC8 ...and the fallback closes once it has landed", B.log.size() == 1 && B.log[0] == "gate2->closed", joined(B.log));
        ok("FC9 the collector never stopped", rt.collectorOn());
      }
      {
        StubBus local, A, B; topo::NodeBus nb; topo::TopologyRuntime rt;
        nb.setLocal(&local, "primary"); nb.registerRemote("nodeA", &A); nb.registerRemote("nodeB", &B);
        rt.begin(&nb);
        std::string err; rt.adopt(shop.c_str(), shop.size(), err);
        rt.setMachinePower("toolX", 200);
        run(rt, {&A, &B}, 1000, 5000);
        A.up = false; B.up = false;
        run(rt, {&A, &B}, 5500, 5500 + presume - 1000);
        ok("FC10 every board lost: the collector runs while the gate is still open", rt.collectorOn());
        run(rt, {&A, &B}, 5500 + presume, 5500 + presume + 2000);
        ok("FC11 ...and stops once no gate can be open — no suction rather than a dead-head", !rt.collectorOn());
      }
      {
        StubBus local, A, B; topo::NodeBus nb; topo::TopologyRuntime rt;
        nb.setLocal(&local, "primary"); nb.registerRemote("nodeA", &A); nb.registerRemote("nodeB", &B);
        rt.begin(&nb);
        std::string err; rt.adopt(shop.c_str(), shop.size(), err);
        B.up = false;
        rt.setMachinePower("toolY", 200);
        run(rt, {&A, &B}, 1000, 6000);
        ok("FC12 a tool whose board is lost: its gate cannot open", B.log.empty());
        ok("FC13 ...but a gate on a live board opens instead", joined(A.log).find("gate1->open") != std::string::npos, joined(A.log));
        ok("FC14 ...and the collector runs on it rather than not at all", rt.collectorOn());
      }
      {
        StubBus local, A, B; topo::NodeBus nb; topo::TopologyRuntime rt;
        nb.setLocal(&local, "primary"); nb.registerRemote("nodeA", &A); nb.registerRemote("nodeB", &B);
        rt.begin(&nb);
        std::string err; rt.adopt(shop.c_str(), shop.size(), err);
        rt.setMachinePower("toolX", 200);
        run(rt, {&A, &B}, 1000, 5000);
        A.up = false;
        run(rt, {&A, &B}, 5500, 10000);
        A.up = true;
        run(rt, {&A, &B}, 10500, 60000);
        ok("FC15 a blip shorter than the delay never believes the gate closed", gateState(rt, "gate1") == "open" && rt.collectorOn());
      }
    }

  // ── bus — bus servos (2026-11-01). Same cases as the "bus —" block of nodelink.test.js, same order; the JS-only ones
  // (WELCOME validation, which only a brain written in JS does) are skipped, not renumbered. ──
  {
    using namespace topo::nodelink;
    ok("bus — B1 six servos a board, numbers 2..253, 1 is unassigned, max angle 359, report every 10 s",
       kMaxBusServos == 6 && kMinBusId == 2 && kMaxBusId == 253 && kBusIdUnassigned == 1 && kMaxBusAngle == 359 && kBusReportMs == 10000);
    DynamicJsonDocument sel(1024);
    deserializeJson(sel, R"({"id":"v1","kind":"servoGate","servo":{"bus":7,"referenceAngle":270,"maxAngle":359},
                             "states":[{"id":"open","isClosed":false,"offsetDeg":0},{"id":"closed","isClosed":true,"offsetDeg":-90}]})");
    DynamicJsonDocument f(512);
    const bool built = buildSetFrame(f.to<JsonObject>(), 3, "v1", sel.as<JsonObjectConst>(), "open");
    ok("bus — B2 a bus valve SET names its servo, not a channel", built && f["bus"] == 7 && !f.containsKey("channel"));
    ok("bus — B3 and carries no PWM pulse range", !f.containsKey("minUs") && !f.containsKey("maxUs"));
    auto parseSet = [](const std::string& j, SetCommand& c) {
      DynamicJsonDocument d(512); deserializeJson(d, j); const char* err = nullptr;
      return parseSetFrame(d.as<JsonObjectConst>(), c, err);
    };
    std::string wire; serializeJson(f, wire);
    SetCommand c{};
    ok("bus — B4 an angle past 180 is fine on a bus servo", parseSet(wire, c) && c.bus == 7 && c.channel == -1 && c.angle == 270);
    ok("bus — B5 360 is not", !parseSet(R"({"t":"SET","seq":1,"selectorId":"v","stateId":"o","drive":"servo","bus":7,"angle":360})", c));
    ok("bus — B6 channel and bus together are refused", !parseSet(R"({"t":"SET","seq":1,"selectorId":"v","stateId":"o","drive":"servo","bus":7,"channel":0,"angle":90})", c));
    ok("bus — B7 servo number 1 is refused on a SET", !parseSet(R"({"t":"SET","seq":1,"selectorId":"v","stateId":"o","drive":"servo","bus":1,"angle":90})", c));
    ok("bus — B8 a slider on a bus board names its servo",
       parseSet(R"({"t":"SET","seq":4,"selectorId":"s","stateId":"p1","drive":"linear","bus":9,"positionMm":120})", c) && c.bus == 9 && !c.isServo);
    DynamicJsonDocument w(512);
    buildWelcome(w.to<JsonObject>(), "dustgate-wall", "xiao_c5", "x", 0, 6);
    ok("bus — B9 a bus board says how many it can drive", w["caps"]["bus"] == 6);
    buildWelcome(w.to<JsonObject>(), "n", "xiao_c5", "x", 2, 0);
    ok("bus — B10 a PWM board says 0", w["caps"]["bus"] == 0);
    auto parseServo = [](const char* j, ServoOrder& o) {
      DynamicJsonDocument d(256); deserializeJson(d, j); const char* err = nullptr;
      return parseServoFrame(d.as<JsonObjectConst>(), o, err);
    };
    ServoOrder o;
    ok("bus — B13 find validates", parseServo(R"({"t":"SERVO","seq":5,"op":"find"})", o) && o.op == 0);
    ok("bus — B14 assign to 12 validates", parseServo(R"({"t":"SERVO","seq":6,"op":"assign","to":12})", o) && o.to == 12);
    ok("bus — B15 assign to 1 is refused", !parseServo(R"({"t":"SERVO","seq":6,"op":"assign","to":1})", o));
    ok("bus — B16 wiggle needs a number", !parseServo(R"({"t":"SERVO","seq":7,"op":"wiggle"})", o));
    ok("bus — B17 torque needs on", !parseServo(R"({"t":"SERVO","seq":8,"op":"torque","bus":4})", o));
    ok("bus — B18 torque off validates", parseServo(R"({"t":"SERVO","seq":8,"op":"torque","bus":4,"on":false})", o) && o.bus == 4 && !o.on);
    ok("bus — B19 an unknown op is refused", !parseServo(R"({"t":"SERVO","seq":9,"op":"spin"})", o));
    ok("bus — B20 the ops, in order", kServoOpCount == 7 && std::string(kServoOps[0]) == "find" && std::string(kServoOps[1]) == "assign" &&
       std::string(kServoOps[2]) == "wiggle" && std::string(kServoOps[3]) == "torque" && std::string(kServoOps[4]) == "reset" && std::string(kServoOps[5]) == "scan" && std::string(kServoOps[6]) == "centre");
    DynamicJsonDocument r(256);
    buildServoReply(r.to<JsonObject>(), 5, true, nullptr, "garbled");
    ok("bus — B21 a garbled find reply", r["found"] == "garbled" && r["ok"] == true);
    JsonArray ids = buildServoReply(r.to<JsonObject>(), 10, true, nullptr, nullptr, true);
    ids.add(1); ids.add(4); ids.add(7);
    ok("bus — B22 a scan reply lists the numbers", r["ids"].size() == 3 && r["ids"][2] == 7);
    buildServoReply(r.to<JsonObject>(), 5, true, "x");
    ok("bus — B24 an ok reply carries no err", !r.containsKey("err"));
    BusServoReport rep[2];
    rep[0].id = 4; rep[0].ok = true; rep[0].deg = 271.5f; rep[0].load = -12; rep[0].peak = 16; rep[0].v = 12.1f; rep[0].temp = 31; rep[0].reads = 120; rep[0].moves = 3;
    rep[1].id = 7; rep[1].ok = false; rep[1].missed = 3; rep[1].reads = 120;
    DynamicJsonDocument b(1024);
    buildBus(b.to<JsonObject>(), rep, 2);
    ok("bus — B25 a report with one silent servo", b["servos"].size() == 2 && b["servos"][0]["peak"] == 16 && b["servos"][0]["moves"] == 3 &&
       !b["servos"][1].containsKey("deg") && b["servos"][1]["missed"] == 3);
    DynamicJsonDocument pg(128);
    buildPong(pg.to<JsonObject>(), -61, 2);
    ok("bus — B28 a PONG may carry the link", pg["rssi"] == -61 && pg["drops"] == 2);
    FailsafePlan plan; SensorSpec specs[kMaxSensorsPerNode]; size_t n = 0; const char* err = nullptr;
    DynamicJsonDocument cfg(512);
    deserializeJson(cfg, R"({"t":"CONFIG","seq":11,"sensors":[],"failsafe":{"closeAfterMs":30000,"close":[{"drive":"servo","bus":4,"angle":300}]}})");
    ok("bus — B31 a failsafe may close a bus gate",
       parseConfigFrame(cfg.as<JsonObjectConst>(), specs, kMaxSensorsPerNode, n, plan, err) && plan.n == 1 && plan.close[0].bus == 4 && plan.close[0].angle == 300);
    ok("bus — B32 centre validates", parseServo(R"({"t":"SERVO","seq":12,"op":"centre","bus":4})", o) && o.op == 6 && o.bus == 4);
    ok("bus — B33 centre needs a number", !parseServo(R"({"t":"SERVO","seq":12,"op":"centre"})", o));
    {
      auto middle = [](const char* servo) {
        DynamicJsonDocument sel(512), f(512);
        deserializeJson(sel, std::string(R"({"id":"v1","kind":"servoGate","states":[{"id":"open","offsetDeg":0}],"servo":)") + servo + "}");
        return buildSetFrame(f.to<JsonObject>(), 1, "v1", sel.as<JsonObjectConst>(), "open") && f.containsKey("centre") ? f["centre"].as<int>() : 9999;
      };
      ok("bus — B34 a gate SET carries its servo's middle, 0 when it was never lined up",
         middle(R"({"bus":7,"referenceAngle":180,"centre":-340})") == -340 && middle(R"({"bus":7,"referenceAngle":180})") == 0);
      auto parseSet = [](const char* where, SetCommand& c) {
        DynamicJsonDocument d(384); const char* e = nullptr;
        deserializeJson(d, std::string(R"({"t":"SET","seq":1,"selectorId":"v","stateId":"open","drive":"servo","angle":90,)") + where + "}");
        return parseSetFrame(d.as<JsonObjectConst>(), c, e);
      };
      SetCommand c;
      ok("bus — B35 a middle on a PWM SET is refused", !parseSet(R"("channel":0,"centre":5)", c));
      ok("bus — B36 a middle past half a turn is refused", !parseSet(R"("bus":7,"centre":2048)", c));
      ok("bus — B36b a jog names none, and is not checked", parseSet(R"("bus":7)", c) && !c.hasCentre && parseSet(R"("bus":7,"centre":-340)", c) && c.hasCentre && c.centre == -340);
    }
    deserializeJson(cfg, R"({"t":"CONFIG","seq":11,"sensors":[],"failsafe":{"closeAfterMs":30000,"close":[{"drive":"servo","bus":4,"angle":270,"centre":-340}]}})");
    ok("bus — B37 a failsafe close carries it too",
       parseConfigFrame(cfg.as<JsonObjectConst>(), specs, kMaxSensorsPerNode, n, plan, err) && plan.close[0].hasCentre && plan.close[0].centre == -340);
  }

  printf("\n%d/%d passed%s\n", passed, passed + failed,
         failed ? (", " + std::to_string(failed) + " FAILED").c_str() : "");
  return failed ? 1 : 0;
}
