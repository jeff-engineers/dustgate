// =============================================================================
// TopologyRuntime.h — the device layer that turns decisions into motion.
//
// TopologyController.h calls this "a thin device layer (the main sketch)". This
// is it, factored out of the sketch so it stays host-testable. It owns:
//
//   • the parsed document (adopted at boot and on PUT /api/topology): a shop
//   • a topo::Controller (the brain: machine power in, routed states + per-system
//     plans out)
//   • a MOVE QUEUE, drained one move at a time through NodeBus
//
// Why a queue and not a loop: TopologySequencer already orders the moves
// make-before-break, and issuing them one at a time — never starting the next
// until NodeBus::busy() clears — is what keeps the one-servo-at-a-time current
// budget honored (RFC §7). Executing the plan is therefore a small state machine
// pumped from loop(), not a blocking sequence.
//
// THE QUEUE STAYS SHOP-WIDE AND SERIAL even though the air in two systems never
// mixes. The current budget is a property of the power supply, not of a duct
// run, so two systems transitioning at once would break it just as thoroughly as
// two gates in one (RFC §10.2). Plans are therefore CONCATENATED in system
// order, never interleaved: interleaving would let system B's break land between
// system A's make and A's break, which is precisely the dead-head the sequencer
// exists to prevent. Each queued move carries its systemId so the collector
// policy below can be answered per blower.
//
// The runtime plans from HARDWARE truth, not from the brain's optimistic view.
// Controller::reconcile() adopts its routed states the moment it decides them,
// but the valves haven't moved yet — so re-planning off the controller's states
// would silently drop moves whenever two power events land between two loop
// passes (tool A off + tool B on in one poll tick: the routine case). The
// runtime therefore keeps its own `_hwStates` — what has actually been commanded
// — and re-runs planShopTransition() from there each time the destination
// changes. The brain owns the destination; the runtime owns the journey.
//
// Collector policy (the other half of "never dead-head"). EVERY CLAUSE BELOW IS
// PER SYSTEM: a shop with a 4" cyclone and a 2.5" wall unit has two blowers, two
// coast timers and two dead-head verdicts, and answering for one of them with
// the other's state is the failure this layer exists to prevent.
//   OFF at idle COASTS — the blower keeps running for control.offDelayMs after
//   the last machine on ITS system stops drawing. A bandsaw spinning down still
//   throws dust, and without this the blower short-cycles between cuts on the
//   table saw. Safe by construction: an idle system's queued moves are dropped
//   and its gates HELD, so no path can close underneath a coasting blower.
//   OFF from dead-head risk is IMMEDIATE and cancels any coast — that off is a
//   safety stop, not an idle.
//   ON is deferred until that system's OPENING moves have drained, so a blower
//   only ever starts against an already-open path. (Until 2026-09-28 it waited
//   for every queued move; a switch-on now re-closes every gate — see
//   markReassert — and the closes cannot seal a path that is already open.) A tool starting mid-coast just keeps it
//   on. A failed MAKE in that system holds it off only when no gate the brain
//   can SEE is open (D-85, 2026-10-20; it used to hold it off outright): a lost
//   board's gate cannot open, but another on a live board can (keepAVisiblePath),
//   and some suction beats none. A failed break only leaks suction, so it doesn't
//   block. Nothing starts into a sealed system, a running blower with no open gate
//   at all stops, and the last gate the brain can see open is never closed under a
//   running blower. deadHeadRisk forces OFF regardless. A lost board's gates: see
//   trackLostBoards().
//   A MANUAL RUN (setCollectorManual) is a blower running because a person said
//   so, with no machine asking for it. It holds — there is no automation to hand
//   back to — and it never coasts, because a coast catches the dust still in the
//   pipe after a cut and nothing was being cut. It obeys every rule above: the
//   path is opened first (queued moves, drained before ON, exactly like a tool
//   transition), so "never dead-head" is not weakened by it. Mirrors
//   setCollectorManual() in shared/device-model/topology-device.js — the paired
//   cases live in manual-blower.test.js and test_manual_blower.cpp.
//
// PURE — ArduinoJson + STL only, NO Arduino.h. `nowMs` is injected so the host
// conformance test can drive time deterministically.
// =============================================================================

#pragma once
#include "LayoutGate.h"
#include "RfDefaults.h"    // rf::kRocklerAddress — the collector stop in a board's fail-closed plan
#include "../utils/JsonAlloc.h"
#include "CollectorPlugState.h"
#include <ArduinoJson.h>
#include "TopologyController.h"
#include "NodeBus.h"
#include "SensorPlan.h"   // what the layout wants watched, resolved once
#include "NodeLink.h"   // nodelink::kSenseStaleMs — how long a CT reading stays good
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <set>
#include <memory>
#include <string>
#include <vector>

namespace topo {

// Synthetic wattage for a manually-switched-on machine.
//
// It has to clear that machine's OWN threshold and nothing more, so it is derived
// per machine rather than being one enormous constant. It used to be 100000.0f —
// "above any threshold anyone could set" — which was harmless only while nothing
// displayed the number. /api/status publishes it as `watts`, the build canvas now
// draws that on the tool, and a hand-switched tool read as 100.0 kW: 833 A at
// 120 V, on a plug rated for 15.
//
// Three times the trip point makes the same activation decision and reads like a
// machine. The floor keeps it strictly positive when a threshold is set to 0, so
// "manually on" can never be indistinguishable from "drawing nothing". Mirrors
// setMachineManual() in dustgate-ui/.../demo-api.service.ts — see the twin-pair
// table in CLAUDE.md.
static inline float manualWattsFor(float threshold) {
    return threshold > 0.0f ? threshold * 3.0f : 15.0f;
}

// Coast-down used when the collector element doesn't name one. Not zero on
// purpose: every shop wants some, and the stop-selection path's equivalent slack
// is 3 s. Jeff's call, 2026-08-19, when the setting got a UI at last.
// CHANGE THIS AND CHANGE DEFAULT_COLLECTOR_OFF_DELAY_MS in
// shared/device-model/topology-device.js — the conformance suite compares them.
static const uint32_t kDefaultCollectorOffDelayMs = 5000;

// Equal JSON, ignoring the key `skip` at the TOP level only. Objects compare by key (order does not matter), arrays by
// position, numbers by value (90 equals 90.0).
inline bool sameJson(JsonVariantConst a, JsonVariantConst b, const char* skip = nullptr) {
    if (a.is<JsonObjectConst>() || b.is<JsonObjectConst>()) {
        if (!a.is<JsonObjectConst>() || !b.is<JsonObjectConst>()) return false;
        JsonObjectConst oa = a.as<JsonObjectConst>(), ob = b.as<JsonObjectConst>();
        size_t na = 0, nb = 0;
        for (JsonPairConst kv : oa) {
            if (skip && std::strcmp(kv.key().c_str(), skip) == 0) continue;
            na++;
            if (!ob.containsKey(kv.key().c_str()) || !sameJson(kv.value(), ob[kv.key().c_str()])) return false;
        }
        for (JsonPairConst kv : ob) if (!(skip && std::strcmp(kv.key().c_str(), skip) == 0)) nb++;
        return na == nb;
    }
    if (a.is<JsonArrayConst>() || b.is<JsonArrayConst>()) {
        if (!a.is<JsonArrayConst>() || !b.is<JsonArrayConst>()) return false;
        JsonArrayConst xa = a.as<JsonArrayConst>(), xb = b.as<JsonArrayConst>();
        if (xa.size() != xb.size()) return false;
        for (size_t i = 0; i < xa.size(); i++) if (!sameJson(xa[i], xb[i])) return false;
        return true;
    }
    if (a.isNull() || b.isNull()) return a.isNull() && b.isNull();
    if (a.is<const char*>() || b.is<const char*>()) {
        const char* sa = a.as<const char*>(); const char* sb = b.as<const char*>();
        return sa && sb && std::strcmp(sa, sb) == 0;
    }
    if (a.is<bool>() || b.is<bool>()) return a.is<bool>() && b.is<bool>() && a.as<bool>() == b.as<bool>();
    return a.as<double>() == b.as<double>();
}

// THE SAME PHYSICAL GATE, before and after a layout save: everything about a selector but its name. A gate whose board,
// channel, angles, stops or states changed may now sit somewhere else, so what the brain believed about it no longer
// holds. Mirrors sameHardware() in shared/device-model/topology-device.js — layout-save.test.js ↔ test_layout_save.cpp.
inline bool sameHardware(JsonObjectConst a, JsonObjectConst b) { return sameJson(a, b, "name"); }

// A move that has been issued but whose bus rejected it (offline node, missing
// calibration). Surfaced through /api/status so the UI can say which gate.
// No default member initializers: the ESP32 toolchain builds at gnu++11, where
// that would make this a non-aggregate and break the brace-init call sites.
// Something that was asked for and is not happening. Shape and codes are in
// shared/device-model/topology-device.js ("Problems"); the two collector codes
// are derived below, the rest are RAISED by firmware.ino, which sees the links,
// the transmitter and the plugs.
struct Problem {
    std::string code;
    std::string severity;   // "bad" | "warn"
    std::string subjectType;
    std::string subjectId;
    std::string text;
    uint32_t    sinceMs;
};
static const char* const kProblemNoStart = "Commanded on but drawing nothing \xE2\x80\x94 check the breaker, the cord and the remote.";
static const char* const kProblemBlind   = "Commanded on, but its plug isn't answering \xE2\x80\x94 can't tell whether it is running.";
// A collector DustGate cannot switch (no control.outlet, no control.rf) is run by hand, so "commanded on" is false and
// "check the breaker and the remote" accuses a machine nobody asked. The person is asked instead, and only when something
// watches the blower: with nothing watching, the woodworker is trusted to know. PROBLEM_TEXT.needsStart in topology-device.js.
static const char* const kProblemBinFull = "The dust bin is full \xE2\x80\x94 empty it before the next cut.";
static const char* const kProblemNeedsStart = "A tool is running and the dust collector isn't \xE2\x80\x94 please turn it on.";
// A gate wired to the same board port as another (sharedChannelGates, D-88): neither is moved, so say how to fix it.
static const char* const kProblemSharedChannel = "Wired to the same board port as another gate, so DustGate won't move either \xE2\x80\x94 give each gate its own port on the layout.";

struct FailedMove {
    std::string systemId;
    std::string selectorId;
    std::string toState;
    std::string reason;
    bool        isBreak;   // a failed make blocks its blower; a failed break doesn't
};

// A queued move, tagged with the system whose blower it belongs to.
struct QueuedMove {
    std::string systemId;
    Move        move;
};

// Everything the device knows about one blower.
struct CollectorState {
    bool     running;
    bool     coasting;      // still energized, but only to finish spinning the ducts clear
    uint32_t coastUntilMs;
    bool     desired;       // the brain wants this system routing air
    bool     deadHeadRisk;
    bool     manualRun;     // a person switched this blower on; no machine is asking

    // ── What the plug says, fed in from the outlet layer ─────────────────────
    //
    // `running` above is what we COMMANDED. These are what came back, and the
    // gap between them is the whole point: every way we command a blower is
    // STATELESS — a servo pressing a fob, an RF frame — so what we sent proves
    // nothing and only the draw does.
    //
    // The verdict is now computed HERE TOO, in CollectorPlugState.h, a matched
    // pair with collectorPlugState() in topology-device.js. It used to live only
    // in JS, on the reasoning that the firmware reports and the browser judges;
    // that stopped being good enough when the sender became stateless, because a
    // browser nobody has open cannot be the only thing that notices a blower
    // failed to start.
    bool     plugKnown;     // false = nothing has reported; omit `plug` entirely
    bool     plugReachable;
    float    plugWatts;
    uint32_t plugOnForMs;   // how long it has been commanded on, AS THE FEED SAID
    // When `running` last went true, by the runtime's own clock (0 = not running,
    // or no clock). The feed's age cannot be trusted for this: a clamp's is how
    // long the clamp has read ON — 0 for a blower that never started — and a
    // pressed remote has no switch to time. Either way the state read "starting"
    // for ever, so a collector that never started was never judged not-starting
    // and never pressed a second time (found 2026-10-03). See commandedForMs().
    uint32_t runningSinceMs;

    // ── Dust bin, fed in from whatever is watching the sensor ────────────────
    //
    // Same contract as the plug above: the runtime REPORTS and never judges. The
    // debounce lives in utils/BinSensor.h and the inversion lives in the wiring,
    // so by the time it reaches here it is simply "full, or not".
    //
    // `binKnown` false means NOBODY IS WATCHING — omit `bin` entirely. An
    // unwatched bin and an empty bin are different claims, and defaulting to
    // "not full" would quietly promise a warning that can never come.
    bool     binKnown;
    bool     binFull;
};

class TopologyRuntime {
public:
    void begin(NodeBus* bus) { _bus = bus; }

    // Parse and adopt a document. Replaces any current one. The FIRST layout starts the brain from nothing (no readings,
    // every gate seeded closed); a layout that replaces one carries over what is still true — see "a save is not a reboot"
    // below. Returns false with `err` set if the JSON won't parse; clear() first for a true reset.
    bool adopt(const char* json, size_t len, std::string& err) {
        // ArduinoJson v6 needs a heap doc sized for the parse tree, not the text.
        // 2x + slack covers the key/value overhead of these documents; a bad
        // guess surfaces as NoMemory rather than silent truncation.
        //
        // 3x on a 64-bit host: ArduinoJson's nodes are pointer-sized, so the same tree needs half again the pool on the
        // native brain as on the ESP32 — 2x was enough for the ESP32 and a real shop layout (6.4 KB, edited in the app)
        // answered NoMemory on the Mac, refusing a perfectly good save (2026-10-06).
        size_t cap = len * (sizeof(void*) > 4 ? 4 : 2) + 2048;
        std::unique_ptr<BigJsonDocument> doc(new BigJsonDocument(cap));
        DeserializationError e = deserializeJson(*doc, json, len);
        if (e) { err = e.c_str(); return false; }
        if (!doc->is<JsonObject>()) { err = "topology must be an object"; return false; }

        // ── ONLY A SHOP IS A LAYOUT ──────────────────────────────────────────
        //
        // REFUSED WITH A SENTENCE, not ignored: a board with a rejected layout is otherwise indistinguishable from a
        // board with no layout, and both are one blue LED (an evening lost to that on 2026-09-17). The message rides
        // g_topoRejectReason to the BAD LAYOUT light, the screen, and /api/status. A document without systems[] gets
        // the same plain shape error as any other malformed one (the old single-system format got a sentence of its own
        // until 2026-10-16; nothing has written one in months).
        // The structural gate both brains apply (LayoutGate.h): one primary, at least one system, one collector each.
        if (!layoutGate(doc->as<JsonObjectConst>(), err)) return false;

        // ── A SAVE IS NOT A REBOOT (2026-10-06) ──────────────────────────────
        //
        // Every adopt used to start the brain from nothing: readings, who switched on when, where each gate was sent and
        // whether each blower was running. A layout is saved while the shop RUNS — a trip point tuned from the phone with the
        // saw going, a plug paired, the clamp heal on the Boards screen — and that reset did damage: the blower the brain had
        // started read as one a PERSON had started (its press bookkeeping went with it), so nothing ever pressed it off; a
        // hand-switched tool kept its "manual" flag but lost its watts, so its gate and blower quietly let go; and every
        // running tool read as switching on again.
        //
        // So what the new layout leaves standing carries over: machines and blowers by id, and a gate only when it is the
        // same physical gate (sameHardware(): everything but its name). A gate the save changed is seeded closed, which is
        // what "unknown" has always meant here, so a blower whose open gate was edited mid-cut gets the dead-head stop that
        // case deserves. The shells keep their press bookkeeping the same way (rebuildPressers, syncTopologyOutlets).
        const bool carrying = _loaded && _doc;
        std::set<std::string> sameGates;
        Controller::Memory ctrlWas;
        std::map<std::string, std::string> hwWas, lastMoveWas;
        std::map<std::string, CollectorState> collectorsWas;
        std::set<std::string> reassertWas;
        std::map<std::string, InFlightMove> inFlightWas;
        if (carrying) {
            sameGates = unchangedGates(_doc->as<JsonObjectConst>(), doc->as<JsonObjectConst>());
            ctrlWas = _ctrl.memory();
            hwWas = _hwStates; lastMoveWas = _lastMoveOnBoard; collectorsWas = _collectors; reassertWas = _reassert;
            inFlightWas = _inFlight;
        }

        _doc = std::move(doc);
        _sharedChannel = sharedChannelGates(_doc->as<JsonObjectConst>());
        _ctrl.setTopology(_doc->as<JsonObjectConst>());
        _queue.clear();
        _failed.clear();
        _stuck.clear();
        _raised.clear();
        // Physical position is unknown after a config change; seed the same way
        // the brain does (every selector at its closed state) so the two agree.
        _hwStates = _ctrl.actuatorStates();
        _inFlight.clear();
        _settle.clear();
        _settleQueue.clear();
        _reassert.clear();
        _lastMoveOnBoard.clear();
        _collectors.clear();
        for (const SystemView& sys : systemsOf(topology()))
            // Value-initialised rather than listed positionally. The struct
            // has twelve members and this used to name ten, leaving binKnown
            // and binFull to fall off the end — correct by luck, and exactly
            // what breaks silently when someone inserts a field in the middle.
            // The comment on the struct explains why it has no default member
            // initializers (gnu++11 aggregate rules), which is the same reason
            // this cannot simply be `CollectorState c;`.
            _collectors[std::string(sys.id ? sys.id : "")] = CollectorState{};

        if (carrying) {
            _ctrl.restore(ctrlWas, sameGates);
            for (auto& kv : _hwStates) {
                if (!sameGates.count(kv.first)) continue;
                auto w = hwWas.find(kv.first);
                if (w != hwWas.end()) kv.second = w->second;
            }
            for (auto& kv : _collectors) {
                auto c = collectorsWas.find(kv.first);
                if (c != collectorsWas.end()) kv.second = c->second;
            }
            for (auto& kv : lastMoveWas) if (sameGates.count(kv.second)) _lastMoveOnBoard.insert(kv);
            for (const std::string& s : reassertWas) if (sameGates.count(s)) _reassert.insert(s);
            // A move still on a bus belongs to a blower that is still here: keep holding it until the move lands.
            for (auto& kv : inFlightWas) if (_collectors.count(kv.second.systemId)) _inFlight.insert(kv);
        }
        _loaded = true;
        pushSensorConfig();
        pushServoPulseRange();
        // Re-decide at once against the new layout (a new trip point, a tool moved to another gate, a machine removed),
        // rather than at the next reading — a clamp-sensed tool may not report again until it changes.
        if (carrying) ingest(_ctrl.reconcile());
        return true;
    }

    // The shop's PWM servo pulse range, from the layout's `servo` block (the Settings page), to every board: the brain's own
    // servos and every node link, which puts it on each servo SET. Absent or out of bounds is the default
    // (kDefaultServoMinUs in NodeLink.h) — a range that cannot be right must not reach a servo.
    void pushServoPulseRange() {
        if (!_bus || !_doc) return;
        int lo, hi; servoPulseRange(lo, hi);
        _bus->setServoPulseRange(lo, hi);
    }
    void servoPulseRange(int& lo, int& hi) const {
        JsonObjectConst sv = topology()["servo"];
        lo = sv["minUs"] | nodelink::kDefaultServoMinUs; hi = sv["maxUs"] | nodelink::kDefaultServoMaxUs;
        if (!nodelink::servoRangeOk(lo, hi)) { lo = nodelink::kDefaultServoMinUs; hi = nodelink::kDefaultServoMaxUs; }
    }

    // How long a board waits without hearing the brain before it closes its gates (D-85, Settings): the layout's `failsafe`
    // block, or the default when it is absent or out of bounds. Mirrors shop.js failsafeCloseMs().
    uint32_t failsafeCloseMs() const {
        if (!_doc) return nodelink::kDefaultFailsafeCloseMs;
        JsonVariantConst v = topology()["failsafe"]["closeAfterMs"];
        if (!v.is<long>()) return nodelink::kDefaultFailsafeCloseMs;
        const long ms = v.as<long>();
        return (ms >= (long)nodelink::kMinFailsafeCloseMs && ms <= (long)nodelink::kMaxFailsafeCloseMs) ? (uint32_t)ms
                                                                                                       : nodelink::kDefaultFailsafeCloseMs;
    }

    // Selectors present in both layouts as the same physical gate (sameHardware()). Ids are unique across the shop.
    static std::set<std::string> unchangedGates(JsonObjectConst was, JsonObjectConst now) {
        std::map<std::string, JsonObjectConst> before;
        for (const SystemView& sys : systemsOf(was))
            for (JsonObjectConst e : sys.elements) if (_eq(e["type"], "selector")) before[_str(e["id"])] = e;
        std::set<std::string> same;
        for (const SystemView& sys : systemsOf(now))
            for (JsonObjectConst e : sys.elements) {
                if (!_eq(e["type"], "selector")) continue;
                auto it = before.find(_str(e["id"]));
                if (it != before.end() && sameHardware(it->second, e)) same.insert(it->first);
            }
        return same;
    }

    void clear() {
        _doc.reset();
        _sharedChannel.clear();
        _queue.clear();
        _failed.clear();
        _stuck.clear();
        _raised.clear();
        _manual.clear();
        _hwStates.clear();
        _collectors.clear();
        _inFlight.clear();
        _settle.clear();
        _settleQueue.clear();
        _reassert.clear();
        _lastMoveOnBoard.clear();
        _loaded = false;
    }

    bool loaded() const { return _loaded; }

    // Re-push every board its sensor list.
    //
    // adopt() already does this, but it runs BEFORE the caller has had a chance
    // to map controllerIds onto paired hosts — so on a primary the first push
    // cannot resolve a remote board, and a CT on a node would never be
    // configured. Call this again once the aliases are in place. Idempotent and
    // cheap: a few small frames, and a node re-sent an identical CONFIG simply
    // ACKs it.
    void reconfigureSensors() { pushSensorConfig(); }

    // What every CT node should squeeze by. See sensing/CtTrip.h.
    //
    // PLAIN FLOATS, NOT A sensing::TripParams, and set from outside rather than
    // included: this header compiles against g++ and ArduinoJson for the host
    // tests, and CtTrip needs <Arduino.h>. The sketch hands its own compiled-in
    // values down at boot, which keeps ONE set of numbers in the system — the
    // primary's — and keeps this file testable.
    //
    // ZERO MEANS "SAY NOTHING" per field, so a runtime that was never told (every
    // host test, and the mock) sends the same frames it always did and a node
    // keeps its own values. Same sentinel the wire uses.
    void setSensorTuning(float tripRatio, float minCounts, float clearRatio) {
        _tripRatio = tripRatio; _minCounts = minCounts; _clearRatio = clearRatio;
        if (_loaded) pushSensorConfig();   // a retune is not worth a reboot
    }
    JsonObjectConst topology() const {
        return _doc ? _doc->as<JsonObjectConst>() : JsonObjectConst();
    }

    // Feed a live power reading for one machine. Reconciles and (re)builds the
    // move queue from the resulting plans. Safe to call every poll tick — an
    // unchanged decision produces empty plans and leaves the queue alone.
    //
    // A machine under MANUAL override ignores its plug: the override is the whole
    // point ("just run the collector so I can clear a clog"), and letting a poll
    // tick reporting 0 W switch it back off a second later would make the button
    // look broken.
    // `via` names what read it, for the [TOOL] line: null is a plug (its watts are shown), "clamp" a current clamp.
    void setMachinePower(const std::string& machineId, float watts, const char* via = nullptr) {
        if (!_loaded) return;
        if (_manual.count(machineId)) return;
        const bool wasActive = _ctrl.machineWatts(machineId) >= _ctrl.machineThreshold(machineId);
        const bool nowActive = watts >= _ctrl.machineThreshold(machineId);
        // A tool STARTING (an edge, not a level) ends any hand-switched claim in its systems — see releaseManualsFor().
        if (!wasActive && nowActive) releaseManualsFor(machineId);
        if (wasActive != nowActive) sayTool(machineId, nowActive, via, watts);
        ingest(_ctrl.setMachinePower(machineId, watts));
    }

    // ── THE [TOOL] LINE (2026-10-08) ──────────────────────────────────────────
    // One line when a tool crosses its trip point, either way: "[TOOL] Miter saw on (812 W)". With the move and press
    // lines already in the log, it is what lets one start be timed end to end — tool on → SET → STATE → PRESS — without
    // guessing where the time went ("collector slow to start", TODO.md). The shells hand in their console.
    void setSay(void (*say)(const std::string&)) { _say = say; }
    void sayTool(const std::string& machineId, bool on, const char* via, float watts) {
        if (!_say) return;
        const char* nm = machineDoc(topology(), machineId)["name"] | "";
        char how[32];
        if (via) std::snprintf(how, sizeof(how), " (%s)", via);
        else if (on) std::snprintf(how, sizeof(how), " (%.0f W)", watts);
        else how[0] = '\0';
        _say(std::string("[TOOL] ") + (*nm ? nm : machineId.c_str()) + (on ? " on" : " off") + how);
    }

    // USING ANOTHER TOOL ENDS A HAND-SWITCHED ONE (jeff, 2026-10-06). A manual claim is a person saying "run this", and
    // nothing but a person tapping it off cleared it — so tap the saw on, walk to the planer, tap that on and off, and the
    // gate swung back to a saw nobody was using with the blower still running. Starting any tool that shares a system
    // with it is the signal that the person has moved on. Only the machines that share a SYSTEM: another airflow system
    // has its own blower and nobody there moved anywhere. The released machine's synthetic watts go to 0, so it also
    // leaves the most-recent-wins contest at once; the caller's own reading is applied right after.
    void releaseManualsFor(const std::string& machineId) {
        if (_manual.empty()) return;
        auto ports = portsByMachine(topology());
        auto systemsOfMachine = [&](const std::string& m) {
            std::set<std::string> out;
            auto it = ports.find(m);
            if (it != ports.end()) for (const PortRef& pr : it->second) if (portEnabled(pr.port)) out.insert(pr.systemId);
            return out;
        };
        const std::set<std::string> mine = systemsOfMachine(machineId);
        const std::vector<std::string> held(_manual.begin(), _manual.end());
        for (const std::string& other : held) {
            if (other == machineId) continue;
            bool shares = false;
            for (const std::string& sid : systemsOfMachine(other)) if (mine.count(sid)) shares = true;
            if (!shares) continue;
            _manual.erase(other);
            _ctrl.setMachinePower(other, 0.0f);
        }
    }

    // ── SETTING UP A SLIDER THAT LIVES ON A NODE (2026-10-07) ─────────────────
    //
    // Drive a sliding gate to `mm` from its home end, outside any routing decision, so the slider page can place each
    // outlet. The slider page used to drive only the BRAIN'S OWN rack (/api/home, /api/jog...), which a Pi does not have,
    // so a slider node could not be set up at all ("Couldn't reach the gate" with the board showing green). No new frame:
    // a SET already carries a position in mm, and a node that has no datum homes itself first (dustgate_node.cpp,
    // CALIBRATION), so the first move of a setup is also its home.
    //
    // Refused while anything is running or moving: this is setup, and the shop-wide servo mutex still holds. Afterwards
    // routing must not trust where it last sent this gate, so its position becomes unknown ("") and the next plan moves it.
    // `homeFirst`: the node finds its datum again before moving (SET.home) — the first move of a setup asks for it.
    bool driveLinearTo(const std::string& selectorId, float mm, std::string& why, bool homeFirst = false) {
        if (!_loaded || !_bus) { why = "no layout yet"; return false; }
        JsonObjectConst sel = selectorById(selectorId);
        if (sel.isNull() || !_eq(sel["kind"], "linear")) { why = "that is not a sliding gate"; return false; }
        if (!(mm >= 0.0f && mm <= 3000.0f)) { why = "that position is off the end of the rail"; return false; }
        if (!activeMachines().empty() || collectorOn()) { why = "a tool is running - wait until the shop is quiet"; return false; }
        if (_bus->busy() || transitioning()) { why = "a gate is still moving - try again in a moment"; return false; }
        if (!_bus->onlineFor(sel)) { why = "that board is not linked"; return false; }
        // The selector as the bus needs it, with one made-up state at the asked position.
        DynamicJsonDocument d(1024);
        d["kind"] = "linear";
        d["controllerId"] = sel["controllerId"];
        d["linear"] = sel["linear"];
        if (homeFirst) d["homeFirst"] = true;
        JsonObject st = d.createNestedArray("states").createNestedObject();
        st["id"] = "setup"; st["positionMm"] = mm;
        if (!_bus->setState(selectorId.c_str(), d.as<JsonObjectConst>(), "setup")) { why = "the board refused the move"; return false; }
        _hwStates[selectorId] = "";
        return true;
    }
    // Is any gate moving (a setup move included). Shop-wide, like the servo mutex it reads.
    bool anyGateMoving() const { return _bus && _bus->busy(); }

    // Switch a machine on/off by hand, from the Live view. Every machine is
    // overridable, not just the ones without a plug — a sensed tool sometimes
    // needs running with the blower on for a reason the plug can't know about.
    //
    // Implemented as a synthetic power reading rather than a separate concept, so
    // the routing brain has exactly one notion of "active" and manual machines
    // take part in most-recent-wins alongside sensed ones.
    // Returns false when no such machine exists in the layout. Worth reporting:
    // an unknown id otherwise sets a wattage nothing reads and routes nothing, so
    // a typo'd or stale id looks exactly like a working switch that does nothing.
    bool setMachineManual(const std::string& machineId, bool on) {
        if (!_loaded) return false;
        if (!hasMachine(machineId)) return false;
        const bool wasActive = _ctrl.machineWatts(machineId) >= _ctrl.machineThreshold(machineId);
        if (on) { releaseManualsFor(machineId); _manual.insert(machineId); }
        else    _manual.erase(machineId);
        if (wasActive != on) sayTool(machineId, on, "by hand", 0.0f);
        // Comfortably over any plausible thresholdW; off returns it to 0 W, which
        // is also what a plug reports for a machine at rest.
        ingest(_ctrl.setMachinePower(machineId, on ? manualWattsFor(_ctrl.machineThreshold(machineId)) : 0.0f));
        return true;
    }

    // Run ONE system's blower by hand, or stop it. The Live view's collector card.
    //
    // It HOLDS: a blower with no machine asking for it is running because a person
    // said so, and there is no automation to hand back to. A machine starting on
    // the same system routes over the top as usual and the run outlives it — a
    // blower that switched itself off partway through clearing a clog would be
    // worse than one left running. Only switching it off ends it.
    //
    // Opening the path is the first thing it does, not an afterthought: a system
    // whose gates are all closed (a layout adopted a moment ago, or one stopped by
    // dead-head risk) is exactly what a blower must not start into. Those moves go
    // through the ordinary queue, so ON still waits for them to drain.
    //
    // Returns false for a system that isn't in the layout — a typo'd id otherwise
    // looks exactly like a switch that does nothing.
    /**
     * Hand this system's blower plug reading in, the same way setMachinePower()
     * hands a tool's in. The sketch owns the slot↔system pairing and the clock;
     * this stays pure.
     *
     * `onForMs` is an AGE, not a timestamp — millis() never crosses this seam,
     * which is what keeps the runtime host-testable.
     */
    void setCollectorPlug(const std::string& systemId, float watts, bool reachable,
                          uint32_t onForMs) {
        auto it = _collectors.find(systemId);
        if (it == _collectors.end()) return;
        it->second.plugKnown     = true;
        it->second.plugReachable = reachable;
        it->second.plugWatts     = watts;
        it->second.plugOnForMs   = onForMs;
    }

    // A board's move did not finish — it reset or lost its link mid-move. `_hwStates` is set when a move is COMMANDED, so the
    // brain believes the gate got where it was sent; the board knows better, and nothing else would correct the belief until
    // the next tool switch-on re-asserts every gate. Owe that one selector a fresh command and replan. Only the selector last
    // commanded on that board: the others were not in flight, and re-sending them would move gates for no reason.
    // Called once per fault EDGE by DeviceProblems (the fault stays up until the next move, so level would loop).
    void reassertBoard(const std::string& host) {
        if (!_loaded) return;
        bool any = false;
        for (auto it = _lastMoveOnBoard.begin(); it != _lastMoveOnBoard.end();) {
            if (sameBoard(it->first, host)) { _reassert.insert(it->second); it = _lastMoveOnBoard.erase(it); any = true; }
            else ++it;
        }
        if (any) ingest(_ctrl.reconcile());
    }

    bool setCollectorManual(const std::string& systemId, bool on) {
        if (!_loaded) return false;
        auto it = _collectors.find(systemId);
        if (it == _collectors.end()) return false;
        CollectorState& c = it->second;
        c.manualRun = on;
        if (!on && !machineActiveOn(systemId)) {
            // Off is off. No coast on the way out — see the header note.
            c.running = false;
            c.coasting = false;
        }
        ingest(_ctrl.reconcile());
        return true;
    }

    // What this system's blower is ACTUALLY doing, as opposed to what we asked.
    // The judgement itself is pure and lives in CollectorPlugState.h; this only
    // supplies the state to judge.
    // Is a reading in hand that says this blower is drawing running current?
    // Independent of what we commanded — that is the point: collectorPlugState()
    // answers "off" whenever we are not asking, whatever the wire says.
    bool collectorDrawing(const std::string& systemId) const {
        auto it = _collectors.find(systemId);
        return it != _collectors.end() && it->second.plugKnown && it->second.plugReachable &&
               it->second.plugWatts >= topo::kCollectorRunningW;
    }

    // What the press policy should believe the blower is doing. Differs from
    // collectorPlugStateFor() in one way: collectorPlugState() answers "off"
    // whenever we are not asking, whatever the wire says — right for the app
    // (nothing is wrong) and wrong for a press, which is a toggle and so must know
    // whether the blower is really still drawing before it decides an OFF landed.
    topo::PlugState pressObservation(const std::string& systemId) const {
        // NO FEEDBACK SOURCE AT ALL means NoPlug (open loop), not Unknown. collectorPlugState() says
        // Unknown for a blower we have commanded on that nothing has reported on — right for the app
        // ("the plug is not answering") and wrong for a press: the policy WAITS on Unknown, so a
        // collector with no plug, sensor or clamp was never pressed on at all (found by the native
        // brain's end-to-end test). A layout that names a source and has not heard from it yet is
        // still Unknown: that one genuinely is blind.
        if (!collectorHasOutlet(systemId) && collectorSensorOutlet(systemId).isNull() && !collectorHasClamp(systemId))
            return topo::PlugState::NoPlug;
        topo::PlugState st = collectorPlugStateFor(systemId);
        if (st == topo::PlugState::Off && collectorDrawing(systemId)) return topo::PlugState::Running;
        return st;
    }

    // How long this blower has been COMMANDED on. The runtime's own timer wins
    // whenever it has one; the feed's number is the fallback for a caller that
    // passes no clock (the host tests).
    uint32_t commandedForMs(const CollectorState& c) const {
        if (c.running && c.runningSinceMs && _nowMs) return (uint32_t)(_nowMs - c.runningSinceMs);
        return c.plugOnForMs;
    }

    topo::PlugState collectorPlugStateFor(const std::string& systemId) const {
        auto it = _collectors.find(systemId);
        if (it == _collectors.end())
            return topo::collectorPlugState(false, false, 0.0f, 0, false, false);
        const CollectorState& c = it->second;
        // plugOnForMs is 0 both for "just commanded" and for "never commanded",
        // and `running` is what separates them: a blower we are not asking for
        // has no age to report, and passing haveOnFor=true there would make an
        // idle system look like one that just started.
        return topo::collectorPlugState(c.plugKnown, c.plugReachable, c.plugWatts,
                                        commandedForMs(c), /*haveOnFor=*/c.running,
                                        /*commandedOn=*/c.running);
    }

    bool collectorIsManual(const std::string& systemId) const {
        auto it = _collectors.find(systemId);
        return it != _collectors.end() && it->second.manualRun;
    }

    bool hasMachine(const std::string& machineId) const {
        if (!_loaded) return false;
        for (const std::string& id : machineIds(topology()))
            if (id == machineId) return true;
        return false;
    }

    bool machineIsManual(const std::string& machineId) const { return _manual.count(machineId) > 0; }

    // Map a Shelly plug identity to the machine it powers ("" if none). Thin
    // pass-through so callers don't need the controller.
    std::string machineForOutlet(const char* host, const char* ip) const {
        return _loaded ? _ctrl.machineForOutlet(host, ip) : std::string();
    }

    // Pump the move queue. Issues at most one move per call and never while the
    // bus is busy — that IS the current mutex.
    // `nowMs` is millis() on the device and a fake clock in the host tests — the
    // runtime stays free of Arduino.h. Only the coast-down reads it, so a caller
    // that passes a constant simply never coasts (which is what the pre-coast
    // test call sites do, deliberately).
    void update(uint32_t nowMs = 0) {
        if (!_loaded || !_bus) return;
        _nowMs = nowMs;
        _bus->update();
        pollSensors();

        // Coast expiry is checked here rather than in ingest(): at idle no power
        // events arrive, so ingest() isn't called again and nothing would ever
        // switch the blower off.
        for (auto& kv : _collectors) {
            CollectorState& c = kv.second;
            if (!c.running) c.runningSinceMs = 0;
            else if (!c.runningSinceMs && nowMs) c.runningSinceMs = nowMs;
            if (c.coasting && (int32_t)(nowMs - c.coastUntilMs) >= 0) {
                c.coasting = false;
                c.running  = false;
            }
        }

        // ONE MOVE PER BOARD, NOT PER SHOP (2026-10-08, jeff). The servo mutex is about a SUPPLY, and every board has its
        // own: a second servo starting on the same 5 V rail is what browns a board out, a servo on another board is not.
        // So each board runs one move at a time and different boards move together. MAKE-BEFORE-BREAK still binds across
        // boards: a closing move waits until every opening move of its system has LANDED, wherever it is, or a gate could
        // close before the one replacing it is open. A board busy with anything (a setup jog too) takes nothing new.
        // Moves of one board keep their queue order: once one waits, the board's later ones wait behind it.
        for (auto it = _inFlight.begin(); it != _inFlight.end();) {
            ActuatorBus* b = _bus->busForController(it->second.controllerId.c_str());
            if (b && b->busy()) { ++it; continue; }
            // A MOVE THE BOARD DID NOT MAKE IS NOT MADE (2026-11-23, harness 03). The gate was recorded at its new state
            // when the move was sent; a board that refused it (a gate drawn as a PWM servo on a board reflashed to serial),
            // timed out or lost the link left it somewhere unknown. Counted as moved, a refused OPEN let make-before-break
            // close the old gate behind it and dead-headed the collector. Unknown is not open, so the old gate is held
            // open by the never-close-the-last-visible-open rule below, and the move is failed like one that could not
            // start, which is what holds the blower (D-85) and puts it on the status.
            if (b && b->lastMoveFailed()) {
                FailedMove f{it->second.systemId, it->first, it->second.toState, "its board did not move it", !it->second.isMake};
                _failed.push_back(f);
                _stuck[it->first] = f;
                _hwStates[it->first] = std::string();
            }
            it = _inFlight.erase(it);
        }
        trackLostBoards(nowMs);
        keepAVisiblePath();
        runSettle();
        std::set<std::string> taken;   // boards that start nothing this pass
        for (auto& kv : _inFlight) taken.insert(bareHost(kv.second.controllerId.c_str()));
        issueFrom(_queue, taken);
        issueFrom(_settleQueue, taken);

        // START A BLOWER ONCE ITS SYSTEM HAS SOMEWHERE FOR THE AIR TO GO. It used to wait for this system's opening
        // moves to land every time — 1-3 s on every start (a 90° sweep is 2 s, then the board holds 1 s before it reports
        // arrival), and that is most of "the collector is slow to start". But the shop RESTS OPEN: idle leaves the last
        // tool's gate where it was, and make-before-break keeps it open until the new one has landed. So when a gate is
        // already open — not moving, believed open — the blower starts at once; only a SEALED system (a fresh boot with
        // every gate believed closed, or after a dead-head stop) waits for its make. Never dead-head is unchanged.
        for (auto& kv : _collectors) {
            CollectorState& c = kv.second;
            // A failed MAKE (its board is offline) holds the blower off only when no gate the brain can see is open
            // (D-85): some suction is better than none, and never dead-head still holds.
            if (!c.desired || c.deadHeadRisk || (anyMakeFailed(kv.first) && !visibleOpenPath(kv.first))) continue;
            if (makePending(kv.first) && !openPathNow(kv.first)) continue;
            // A blower started BY HAND has no routing plan behind it to guarantee
            // an open path, so the guarantee is checked here instead, at the
            // moment of starting and after its opening moves have drained.
            if (c.manualRun && !systemHasOpenPath(kv.first)) continue;
            // Never into a sealed system, whatever started it (D-85): with every board that held an open gate gone, the
            // controller still wants the blower, and nothing else here would refuse.
            if (!systemHasOpenPath(kv.first)) continue;
            c.running = true;
        }
    }

    // Issue what may start this pass from one queue (see update()). Erases what it issues or fails.
    void issueFrom(std::deque<QueuedMove>& q, std::set<std::string>& taken) {
        for (auto it = q.begin(); it != q.end();) {
            const Move& m = it->move;
            JsonObjectConst sel = selectorById(m.selectorId);
            const std::string cid = sel.isNull() ? std::string() : _str(sel["controllerId"]);
            const std::string key = bareHost(cid.c_str());
            if (taken.count(key)) { ++it; continue; }
            ActuatorBus* b = sel.isNull() ? nullptr : _bus->busFor(sel);
            if (b && b->busy()) { taken.insert(key); ++it; continue; }            // still moving something of its own
            if (m.isBreak && makeOwed(it->systemId)) { taken.insert(key); ++it; continue; }
            // NEVER CLOSE THE LAST GATE THE BRAIN CAN SEE OPEN on a running system (D-85). Make-before-break already
            // orders this when every make lands; this is for the make that cannot, because its board is gone — without
            // it, routing would shut the fallback path the blower is running on. Held, not dropped: it goes once
            // another visible path is open.
            if (m.isBreak && runningOrWanted(it->systemId) && lastVisibleOpen(it->systemId, m.selectorId)) {
                taken.insert(key); ++it; continue;
            }
            taken.insert(key);
            // Issued (or failed) — either way it is no longer owed. A failed
            // re-assert is recorded like any failed move, not retried forever.
            _reassert.erase(m.selectorId);
            // `_failed` is wiped by every re-decision (ingest), which is every
            // poll tick — so on its own a failure was on the status for a few
            // hundred ms. `_stuck` keeps it until that selector next moves.
            const std::string sysId = it->systemId;
            auto fail = [&](const char* why) {
                FailedMove f{sysId, m.selectorId, m.toState, why, m.isBreak};
                _failed.push_back(f);
                _stuck[m.selectorId] = f;
            };
            if (sel.isNull()) {
                fail("unknown selector");
            } else if (_sharedChannel.count(m.selectorId)) {
                // Failed like a gate on an unlinked board, so the failed-make rules (D-85) hold the blower the same way —
                // but not kept in `_stuck`: gate-shares-channel already says why, and a second row would only repeat it.
                _failed.push_back(FailedMove{sysId, m.selectorId, m.toState, "shares a servo channel with another gate", m.isBreak});
            } else if (cid.empty() && !b) {
                // A gate NOT WIRED to a board (2026-11-23, shop-edit.js unwireGate): legal, routed as closed, and said
                // plainly — it is the person's answer to "this board changed under the gate", not a fault. A brain with
                // servo pads of its own (the frozen ESP32 primary) still reads no board as its own pads (NodeBus
                // busForController); the Pi has none, so there it is simply not wired.
                fail("it isn't wired to a board. Wire it to one on the canvas");
            } else if (!_bus->onlineFor(sel)) {
                fail("its board is offline");
            } else if (!_bus->setState(m.selectorId.c_str(), sel, m.toState.c_str())) {
                const char* why = notSetUp(sel);
                if (!why && b) why = b->refusal();
                fail(why ? why : "its board did not take the move");
            } else {
                _stuck.erase(m.selectorId);
                _hwStates[m.selectorId] = m.toState;   // commanded → hardware truth
                _lastMoveOnBoard[cid] = m.selectorId;
                _inFlight[m.selectorId] = InFlightMove{sysId, cid, !m.isBreak, m.toState};
            }
            it = q.erase(it);
        }
    }

    // Is an opening move of this system queued (routing or settle) or under way? A close waits for these.
    bool makeOwed(const std::string& systemId) const {
        if (makePending(systemId)) return true;
        for (const QueuedMove& q : _settleQueue) if (q.systemId == systemId && !q.move.isBreak) return true;
        return false;
    }

    // Is a gate of this system open RIGHT NOW: not moving, and believed open? An unknown position is not open.
    bool openPathNow(const std::string& systemId) const {
        for (const SystemView& sys : systemsOf(topology())) {
            if (std::string(sys.id ? sys.id : "") != systemId) continue;
            for (JsonObjectConst e : sys.elements) {
                if (!_eq(e["type"], "selector")) continue;
                const std::string id = _str(e["id"]);
                if (_inFlight.count(id)) continue;
                auto it = _hwStates.find(id);
                const char* closed = _closedState(e);
                if (it == _hwStates.end() || it->second.empty()) continue;
                if (!closed || it->second != std::string(closed)) return true;
            }
        }
        return false;
    }

    // ── SETTLE AT BOOT (2026-10-08, jeff) ─────────────────────────────────────
    // After a layout loads from nothing — the brain starting, or a first layout — each system opens ONE gate and
    // closes the rest, so the shop never sits sealed: a person may switch a collector on by hand before any tool runs,
    // and an open gate is also what lets the first tool's blower start at once (see update()). Which gate does not
    // matter; it is the path to the system's first machine, as a hand-started blower uses. Waits until every board of
    // the system is linked (a board that is not cannot move), and a tool or a hand start taking the system first ends
    // it: routing re-asserts every gate then anyway. The shells call this; adopt() does not, so a save never moves a gate.
    void settleAtBoot() {
        if (!_loaded) return;
        for (const SystemView& sys : systemsOf(topology())) _settle.insert(sys.id ? sys.id : "");
    }

    void runSettle() {
        for (auto it = _settle.begin(); it != _settle.end();) {
            const std::string sysId = *it;
            auto cit = _collectors.find(sysId);
            if (cit == _collectors.end() || cit->second.desired || cit->second.running || cit->second.manualRun) {
                dropSettle(sysId); it = _settle.erase(it); continue;     // a tool or a person has this system now
            }
            if (!systemBoardsOnline(sysId)) { ++it; continue; }
            queueSettle(sysId);
            it = _settle.erase(it);
        }
    }
    void dropSettle(const std::string& systemId) {
        for (auto it = _settleQueue.begin(); it != _settleQueue.end();)
            if (it->systemId == systemId) it = _settleQueue.erase(it); else ++it;
    }
    bool systemBoardsOnline(const std::string& systemId) const {
        for (const SystemView& sys : systemsOf(topology())) {
            if (std::string(sys.id ? sys.id : "") != systemId) continue;
            for (JsonObjectConst e : sys.elements)
                if (_eq(e["type"], "selector") && !drivable(e)) return false;
        }
        return true;
    }
    void queueSettle(const std::string& systemId) {
        // The system's first machine in document order with an enabled port here.
        auto ports = portsByMachine(topology());
        std::string target;
        for (const std::string& mid : machineIds(topology())) {
            auto pit = ports.find(mid);
            if (pit == ports.end()) continue;
            for (const PortRef& pr : pit->second) if (pr.systemId == systemId && portEnabled(pr.port)) { target = mid; break; }
            if (!target.empty()) break;
        }
        if (target.empty()) return;   // nothing to open toward
        const ShopRouting r = routeShop(topology(), std::vector<std::string>{target});
        std::map<std::string, std::string> want = _hwStates;
        std::set<std::string> every;
        for (const SystemView& sys : systemsOf(topology())) {
            if (std::string(sys.id ? sys.id : "") != systemId) continue;
            for (JsonObjectConst e : sys.elements) {
                if (!_eq(e["type"], "selector")) continue;
                const std::string id = _str(e["id"]);
                every.insert(id);                              // each gate is COMMANDED, whatever we believe
                auto st = r.states.find(id);
                if (st != r.states.end()) want[id] = st->second;
            }
        }
        std::map<std::string, bool> running;
        for (auto& kv : _collectors) running[kv.first] = kv.second.running;
        for (const SystemPlan& p : planShopTransition(topology(), _hwStates, want, running, &every))
            if (p.systemId == systemId)
                for (const Move& m : p.moves) {
                    _settleQueue.push_back(QueuedMove{systemId, m});
                    _ctrl.noteState(m.selectorId, m.toState);   // what the status shows, as routing's moves do
                }
    }

    // True while there are moves queued or one in flight (anywhere in the shop).
    bool transitioning() const { return !_inFlight.empty() || !_queue.empty() || !_settleQueue.empty(); }

    // True while THIS system still has moves pending or in flight.
    bool transitioning(const std::string& systemId) const {
        for (auto& kv : _inFlight) if (kv.second.systemId == systemId) return true;
        for (const QueuedMove& q : _queue) if (q.systemId == systemId) return true;
        for (const QueuedMove& q : _settleQueue) if (q.systemId == systemId) return true;
        return false;
    }

    // Should this system's dust collector be energized right now?
    bool collectorOn(const std::string& systemId) const {
        auto it = _collectors.find(systemId);
        return it != _collectors.end() && it->second.running;
    }
    // Is ANY blower running: the shop-wide `collectorOn` in /api/status, and the sketch's own lamps.
    bool collectorOn() const {
        for (auto& kv : _collectors) if (kv.second.running) return true;
        return false;
    }
    bool collectorCoasting(const std::string& systemId) const {
        auto it = _collectors.find(systemId);
        return it != _collectors.end() && it->second.coasting;
    }
    bool collectorCoasting() const {
        for (auto& kv : _collectors) if (kv.second.coasting) return true;
        return false;
    }
    bool deadHeadRisk(const std::string& systemId) const {
        auto it = _collectors.find(systemId);
        return it != _collectors.end() && it->second.deadHeadRisk;
    }
    bool deadHeadRisk() const {
        for (auto& kv : _collectors) if (kv.second.deadHeadRisk) return true;
        return false;
    }

    std::vector<std::string> systemIds() const {
        std::vector<std::string> out;
        for (const SystemView& sys : systemsOf(topology())) out.push_back(sys.id ? sys.id : "");
        return out;
    }

    // The switchable plug for one system's blower ("" if the layout names none).
    JsonObjectConst collectorOutlet(const std::string& systemId) const {
        for (const SystemView& sys : systemsOf(topology())) {
            if (std::string(sys.id ? sys.id : "") != systemId) continue;
            return collectorOf(sys)["control"]["outlet"];
        }
        return JsonObjectConst();
    }

    // The SENSE-ONLY plug watching one system's blower ("" if none).
    //
    // Independent of collectorOutlet() above, and the distinction is the whole
    // closed loop (2026-09-10). `control.outlet` is how we SWITCH a blower;
    // `sensor.outlet` is how we WATCH one. A collector commanded by a servo
    // pressing its remote, or by RF, has no control.outlet at all — and every
    // way we press that button is STATELESS, so watching it is the only way to
    // know whether the press landed. See docs/archive/tool-sensing-rfc.md §4.2a/§4.2b.
    //
    // A collector switched by a metering Shelly needs no second device: it
    // senses itself through the plug that switches it, and the sketch falls back
    // to the control plug when this is absent.
    JsonObjectConst collectorSensorOutlet(const std::string& systemId) const {
        for (const SystemView& sys : systemsOf(topology())) {
            if (std::string(sys.id ? sys.id : "") != systemId) continue;
            return collectorOf(sys)["sensor"]["outlet"];
        }
        return JsonObjectConst();
    }

    // Coast-down for one system. Absent means "the shop didn't say", not "none"
    // — see kDefaultCollectorOffDelayMs. An explicit 0 does disable it.
    // The RF transmitter that presses this collector's remote ("" if none).
    // A collector with this has no control.outlet — validateTopology() refuses
    // both, because two ways to command one blower fight each other.
    // Does a CLAMP watch this system's blower? Then pollSensors() owns its
    // reading, and nothing else may write one: a plug's watts landing on top of
    // the clamp's (firmware.ino's collector feed) is two sensors taking turns, and
    // the one the layout chose loses half the time. Same lookup pollSensors uses.
    bool collectorHasClamp(const std::string& systemId) const {
        for (const SystemView& sys : systemsOf(topology())) {
            if (std::string(sys.id ? sys.id : "") != systemId) continue;
            return !clampOf(topology(), collectorOf(sys)).isNull();
        }
        return false;
    }

    JsonObjectConst collectorRf(const std::string& systemId) const {
        for (const SystemView& sys : systemsOf(topology())) {
            if (std::string(sys.id ? sys.id : "") != systemId) continue;
            return collectorOf(sys)["control"]["rf"];
        }
        return JsonObjectConst();
    }

    // The board at this system's collector — where its clamp, bin and transmitter are. "" = this board.
    std::string collectorBoard(const std::string& systemId) const {
        for (const SystemView& sys : systemsOf(topology())) {
            if (std::string(sys.id ? sys.id : "") != systemId) continue;
            return collectorBoardOf(collectorOf(sys));
        }
        return std::string();
    }

    uint32_t collectorOffDelayMs(const std::string& systemId) const {
        for (const SystemView& sys : systemsOf(topology())) {
            if (std::string(sys.id ? sys.id : "") != systemId) continue;
            JsonVariantConst d = collectorOf(sys)["control"]["offDelayMs"];
            return d.isNull() ? kDefaultCollectorOffDelayMs : d.as<uint32_t>();
        }
        return kDefaultCollectorOffDelayMs;
    }

    // Per-selector state the brain believes each actuator is in (shop-wide;
    // selector ids are unique across systems).
    const std::map<std::string, std::string>& actuatorStates() const {
        return _ctrl.actuatorStates();
    }
    const ShopRouting& routing() const { return _ctrl.lastRouting(); }
    std::vector<std::string> activeMachines() const {
        return _loaded ? _ctrl.activeMachines() : std::vector<std::string>();
    }
    const std::vector<FailedMove>& failedMoves() const { return _failed; }

    // Raise or refresh a problem under `key` (idempotent: call it every pass and
    // it keeps its original sinceMs). Clear it when the cause is gone.
    void raiseProblem(const std::string& key, const char* code, const char* severity,
                      const char* subjectType, const std::string& subjectId,
                      const std::string& text, uint32_t nowMs) {
        auto it = _raised.find(key);
        if (it != _raised.end()) { it->second.text = text; return; }
        _raised[key] = Problem{code, severity, subjectType, subjectId, text, nowMs};
    }
    void clearProblem(const std::string& key) { _raised.erase(key); }
    bool hasProblem(const std::string& key) const { return _raised.count(key) > 0; }

    // Does this system's collector name a switchable outlet?
    bool collectorHasOutlet(const std::string& systemId) const {
        for (const SystemView& sys : systemsOf(topology())) {
            if (std::string(sys.id ? sys.id : "") != systemId) continue;
            return !collectorOf(sys)["control"]["outlet"].isNull();
        }
        return false;
    }

    // Serialize the live view into `out`, matching statusView() in
    // shared/device-model/topology-device.js field-for-field so the Live view and
    // the conformance suite see the same shape from firmware and mock:
    //   { actuators, tools, collectorOn, conflicts, reachable }
    // Plus `transitioning`, `failed` and `systems`, which the mock has no
    // analogue for — additive, so the contract holds.
    //
    // `collectorOn` at the top level stays "is ANY blower running". It is the
    // field a single-collector shop has always read, and for the overwhelmingly
    // common one-system case it means exactly what it did. Per-blower truth lives
    // in `systems`, which is where a caller that knows about N systems should
    // look — collapsing two blowers into one boolean is fine for a summary and
    // wrong for a decision.
    void writeStatus(JsonObject out) const {
        JsonObject actuators = out.createNestedObject("actuators");
        JsonObject tools     = out.createNestedObject("tools");
        if (!_loaded) {
            out["collectorOn"] = false;
            out.createNestedArray("conflicts");
            out.createNestedObject("reachable");
            out.createNestedObject("machines");
            out.createNestedObject("systems");
            return;
        }

        for (auto& kv : _ctrl.actuatorStates()) {
            if (kv.second.empty()) actuators[kv.first] = (const char*)nullptr;
            else                   actuators[kv.first] = kv.second;
        }
        // Where routing's intent and the gate part ways because of a lost board (D-85), say where the GATE is: one its
        // board will have closed reads closed, and a fallback held open for a running blower reads open.
        for (const std::string& id : _presumedClosed) { auto h = _hwStates.find(id); if (h != _hwStates.end()) actuators[id] = h->second; }
        for (const std::string& id : _fallback) { auto h = _hwStates.find(id); if (h != _hwStates.end() && !h->second.empty()) actuators[id] = h->second; }
        // EVERY GATE READS WHERE IT IS, not where routing wants it (2026-11-23, harness 03): a close held behind a refused
        // open, or never planned because an idle shop rests where it is, left the status saying "closed" over a gate
        // standing open. A gate moving reads its target (it is on its way); one whose move its board did not make reads
        // unknown (null); a gate never commanded since boot keeps routing's word, as before.
        for (auto& kv : _hwStates) {
            if (_inFlight.count(kv.first)) continue;
            if (kv.second.empty()) actuators[kv.first] = (const char*)nullptr;
            else                   actuators[kv.first] = kv.second;
        }

        // `tools` is keyed by MACHINE, not by port: it answers "what is running",
        // and what runs is a machine. A two-port saw appears once, as it should.
        for (const std::string& id : machineIds(topology())) {
            float w = _ctrl.machineWatts(id);
            JsonObject t = tools.createNestedObject(id);
            t["watts"]  = w;
            t["active"] = w >= _ctrl.machineThreshold(id);
            // So the Live view can show WHY a tool is on — a hand-thrown switch
            // reads differently from a tool the shop noticed by itself.
            if (_manual.count(id)) t["manual"] = true;
        }

        out["collectorOn"] = collectorOn();
        // Additive, like `transitioning`: lets the Live view say "coasting down"
        // instead of showing a blower running with every tool off, which reads as
        // a stuck relay.
        if (collectorCoasting()) out["collectorCoasting"] = true;

        const ShopRouting& r = _ctrl.lastRouting();
        JsonArray conflicts = out.createNestedArray("conflicts");
        for (const ShopConflict& c : r.conflicts) {
            JsonObject o = conflicts.createNestedObject();
            o["systemId"]    = c.systemId;
            o["selectorId"]  = c.selectorId;
            o["winner"]      = c.winner;
            o["winnerState"] = c.winnerState;
            JsonArray losers = o.createNestedArray("losers");
            for (const std::string& l : c.losers) losers.add(l);
        }

        // Keyed by PORT id — the thing that either got air or didn't.
        JsonObject reachable = out.createNestedObject("reachable");
        for (auto& kv : r.reachable) reachable[kv.first] = kv.second;

        // The rolled-up verdict per machine. `stripped` is the one the UI needs
        // to shout about: a machine running with a primary port shut.
        JsonObject machines = out.createNestedObject("machines");
        for (auto& kv : r.machines) {
            JsonObject m = machines.createNestedObject(kv.first);
            m["status"] = machineStatusName(kv.second.status);
            JsonArray routed = m.createNestedArray("routed");
            for (const std::string& p : kv.second.routed) routed.add(p);
            JsonArray blocked = m.createNestedArray("blocked");
            for (const std::string& p : kv.second.blocked) blocked.add(p);
        }

        JsonObject systems = out.createNestedObject("systems");
        for (auto& kv : _collectors) {
            JsonObject s = systems.createNestedObject(kv.first);
            s["collectorOn"]   = kv.second.running;
            s["coasting"]      = kv.second.coasting;
            // So the Live view can say WHY a blower is running with nothing on it,
            // and offer the switch that ends it. Mirrors statusView() in
            // topology-device.js.
            s["manual"]        = kv.second.manualRun;
            s["deadHeadRisk"]  = kv.second.deadHeadRisk;
            s["transitioning"] = transitioning(kv.first);
            // Omitted entirely when no plug has reported: an all-zero reading
            // would render as a dead blower rather than an absent one, which is
            // the opposite of the truth for a shop that starts its collector by
            // hand. Mirrors statusView() in topology-device.js.
            if (kv.second.plugKnown) {
                JsonObject p = s.createNestedObject("plug");
                p["watts"]     = kv.second.plugWatts;
                p["reachable"] = kv.second.plugReachable;
                p["onForMs"]   = commandedForMs(kv.second);
                // The verdict, alongside the facts it came from. Both are sent:
                // the facts because a client may want to render the number, and
                // the state because the device now has an opinion of its own and
                // the OLED reads it without re-deriving anything. A client that
                // computes it from the facts must get the same answer — that is
                // what the matched pair is for.
                p["state"] = plugStateName(collectorPlugStateFor(kv.first));
            }
            // Omitted when nothing is watching this bin, for the same reason the
            // plug is: absent and empty are different claims. Mirrors
            // statusView() in topology-device.js.
            if (kv.second.binKnown) {
                JsonObject b = s.createNestedObject("bin");
                b["full"] = kv.second.binFull;
            }
        }

        out["transitioning"] = transitioning();
        writeProblems(out);
        JsonArray failed = out.createNestedArray("failed");
        for (const FailedMove& f : _failed) {
            JsonObject o = failed.createNestedObject();
            o["systemId"]   = f.systemId;
            o["selectorId"] = f.selectorId;
            o["toState"]    = f.toState;
            o["reason"]     = f.reason;
        }
    }

    // `problems`: derived collector verdicts, failed moves, then whatever
    // firmware raised. Mirrors problemsView() in topology-device.js.
    // ── THE STATUS LIGHTS (D-86, 2026-10-20) ─────────────────────────────────
    // What a board's lights say about the shop, decided here and sent as a resolved ALERT (nodelink::AlertLight), so the
    // node shows it and interprets nothing. The board pixel: a full bin on a system it serves (every such board blinks
    // red, so the whole shop asks for attention), and "I've got the suction" — one of its gates is open and its system's
    // collector runs (the collector's own board: its blower runs). It does not promise the tool in use has suction (a
    // manifold or a slider shares a board), but it is better than nothing. The shop light (every board drives one): red for a
    // full bin, amber when the shop needs a person (any problem), green while a collector it serves runs, off otherwise —
    // the red and amber blinking only while that collector runs.
    static constexpr uint8_t kShopLevel = 64;   // the shop light is meant to be read across a shop, so brighter than a board pixel

    // Does the shop need a person: any problem other than a full bin, which has its own colour. Asked once per pass by
    // the shell and handed to boardLight(), since building the problem list for every board would be the same work N times.
    bool needsAPerson() const {
        DynamicJsonDocument d(8192);
        writeProblems(d.to<JsonObject>());
        for (JsonObjectConst p : d["problems"].as<JsonArrayConst>())
            if (!_eq(p["code"], "bin-full")) return true;
        return false;
    }

    nodelink::AlertLight boardLight(const std::string& controllerId, bool needsPerson) const {
        nodelink::AlertLight l;
        if (!_loaded || !_bus) return l;
        const std::string own = _bus->ownControllerId();
        bool running = false;
        for (const SystemView& sys : systemsOf(topology())) {
            if (!boardServesSystem(sys, controllerId, own)) continue;
            const std::string sid = sys.id ? sys.id : "";
            if (binFull(sid)) l.bin = true;
            if (!collectorOn(sid)) continue;
            running = true;
            if (sameBoard(collectorBoardOf(collectorOf(sys)), controllerId)) { l.suction = true; continue; }
            for (JsonObjectConst e : sys.elements) {
                if (!_eq(e["type"], "selector") || !sameBoard(_str(e["controllerId"]), controllerId)) continue;
                auto h = _hwStates.find(_str(e["id"]));
                const char* closed = _closedState(e);
                if (h != _hwStates.end() && !h->second.empty() && (!closed || h->second != std::string(closed))) l.suction = true;
            }
        }
        // BLINKING ONLY WHILE A COLLECTOR IT SERVES RUNS (jeff, 2026-10-22): that is when someone is working and a warning
        // needs to catch an eye. Idle, the same colour holds SOLID — a shop left with a plug unplugged would otherwise blink
        // at nobody all night. The board pixel's full-bin red follows the same `blink` (StatusLed.h).
        if (l.bin)            { l.r = kShopLevel; l.blink = running; }                          // red
        else if (needsPerson) { l.r = kShopLevel; l.g = kShopLevel / 3; l.blink = running; }    // amber
        else if (running)     { l.g = kShopLevel; }                                             // green
        return l;
    }

    void writeProblems(JsonObject out) const {
        JsonArray arr = out.createNestedArray("problems");
        auto add = [&](const char* code, const char* sev, const char* st, const std::string& id,
                       const std::string& text, bool hasSince, uint32_t since) {
            JsonObject o = arr.createNestedObject();
            o["code"] = code; o["severity"] = sev;
            JsonObject sub = o.createNestedObject("subject");
            sub["type"] = st; sub["id"] = id;
            o["text"] = text;
            if (hasSince) o["forMs"] = (uint32_t)(_nowMs - since);
        };
        for (auto& kv : _collectors) {
            const topo::PlugState st = collectorPlugStateFor(kv.first);
            const bool commandable = collectorHasOutlet(kv.first) || !collectorRf(kv.first).isNull();
            if (st == topo::PlugState::NotStarting) {
                if (commandable) add("collector-no-start", "bad", "system", kv.first, kProblemNoStart, false, 0);
                else             add("collector-needs-start", "warn", "system", kv.first, kProblemNeedsStart, false, 0);
            }
            // A blower nobody asked to run (one run by hand) is allowed to be unreadable; its plug has its own problem.
            else if (st == topo::PlugState::Unknown && kv.second.running && commandable &&
                     (kv.second.plugKnown || collectorHasOutlet(kv.first) || collectorHasClamp(kv.first)))
                add("collector-blind", "bad", "system", kv.first, kProblemBlind, false, 0);
            // A full bin is a fact the beam reports (2026-10-10). PROBLEM_TEXT.binFull in topology-device.js.
            if (kv.second.binKnown && kv.second.binFull)
                add("bin-full", "bad", "system", kv.first, kProblemBinFull, false, 0);
        }
        for (const std::string& id : _sharedChannel)
            add("gate-shares-channel", "bad", "selector", id, kProblemSharedChannel, false, 0);
        for (auto& kv : _stuck) {
            const FailedMove& f = kv.second;
            add("move-failed", f.isBreak ? "warn" : "bad", "selector", f.selectorId,
                std::string("Couldn't move it to ") + f.toState + ": " + f.reason + ".", false, 0);
        }
        for (auto& kv : _raised)
            add(kv.second.code.c_str(), kv.second.severity.c_str(), kv.second.subjectType.c_str(),
                kv.second.subjectId, kv.second.text, true, kv.second.sinceMs);
    }

    // Feed in what the bin sensor says. The CALLER owns the pin, the debounce
    // and the question of which system this is — see localBinSystemId() in
    // utils/BinSensor.h. Calling it at all is what makes `bin` appear in the
    // status; a system nobody calls this for stays silent.
    // Is this system's bin known to be full? False for a bin nobody watches.
    bool binFull(const std::string& systemId) const {
        auto it = _collectors.find(systemId);
        return it != _collectors.end() && it->second.binKnown && it->second.binFull;
    }

    void setBinFull(const std::string& systemId, bool full) {
        auto it = _collectors.find(systemId);
        if (it == _collectors.end()) return;   // no such system: say nothing
        it->second.binKnown = true;
        it->second.binFull  = full;
    }

    // This system's collector's bin sensor, or a null object if it has none.
    // The caller reads `invert` off it — the inversion belongs to the WIRING,
    // not to the firmware build (see boards/xiao_c5.h).
    JsonObjectConst binSensorFor(const std::string& systemId) const {
        if (!_doc) return JsonObjectConst();
        for (const SystemView& sys : systemsOf(topology())) {
            if (!sys.id || systemId != sys.id) continue;
            for (JsonObjectConst e : sys.elements)
                if (_eq(e["type"], "collector")) return e["bin"]["sensor"];
        }
        return JsonObjectConst();
    }

    JsonObjectConst selectorById(const std::string& id) const {
        if (!_doc) return JsonObjectConst();
        for (const SystemView& sys : systemsOf(topology()))
            for (JsonObjectConst e : sys.elements)
                if (_eq(e["id"], id.c_str())) return e;
        return JsonObjectConst();
    }

private:
    // Adopt a fresh decision. The queue is REBUILT (not appended to): a newer
    // decision always supersedes a pending older one — most-recent-wins applies
    // to the plan too. Crucially it is rebuilt from `_hwStates`, so any move the
    // previous plan hadn't executed yet is still in the new one if it's still
    // needed.
    void ingest(const ReconcileResult& r) {
        _failed.clear();
        _queue.clear();
        // A machine SWITCHING ON re-asserts every servo gate in its systems.
        for (const std::string& mid : r.switchedOn) markReassert(mid);

        // What each blower is doing RIGHT NOW, which is what the dead-head
        // question is asked against.
        std::map<std::string, bool> running;
        for (auto& kv : _collectors) running[kv.first] = kv.second.running;

        std::vector<SystemPlan> plans =
            planShopTransition(topology(), _hwStates, r.routing.states, running, &_reassert);

        for (auto& kv : _collectors) {
            const std::string& sysId = kv.first;
            CollectorState&    c     = kv.second;

            auto ait = r.systemActive.find(sysId);
            c.desired = ait != r.systemActive.end() && ait->second;

            const SystemPlan* plan = nullptr;
            for (const SystemPlan& p : plans) if (p.systemId == sysId) { plan = &p; break; }

            // A system a tool or a person has taken is routing's now: a boot settle still waiting for it is moot.
            if (c.desired || c.manualRun) { dropSettle(sysId); _settle.erase(sysId); }

            if (!c.desired && c.manualRun) {
                // Running by hand. Held exactly like an idle system — its gates
                // stay where they are and its moves are not queued — but the
                // blower is WANTED, so it goes through the same ON path an active
                // system uses: update() starts it once this system's moves drain.
                //
                // The dead-head question is asked against the gates we are
                // actually leaving it at, NOT against the plan. The plan's
                // destination for a system with nothing running is "all closed",
                // which is the one destination that dead-heads — and the moves
                // that would get there are precisely the ones being dropped.
                c.desired  = true;
                c.coasting = false;
                // Queued HERE and not in setCollectorManual(): ingest() rebuilds
                // the queue from scratch on every reconcile, so moves pushed
                // before it are thrown away — and re-deriving them each pass also
                // means a system still sealed when the next power event lands
                // gets another go at opening.
                queueOpenPath(sysId);
                // Whether it may actually start is asked in update(), against the
                // gates as they stand once these moves have drained. A verdict
                // recorded here would be a verdict about the system BEFORE the
                // moves that fix it.
                c.deadHeadRisk = false;
                continue;
            }

            if (!c.desired) {
                // Idle. Policy is HOLD: leave this system's gates exactly where
                // they are rather than driving it closed (routing.states would say
                // "all closed", which is the one destination that can dead-head).
                // Its moves are simply not queued — see the queue rebuild below.
                //
                // Judged against the gates AS THEY STAND, not the plan: the plan's
                // destination for an idle system is "all closed", which would
                // dead-head — and is exactly the destination being dropped. Reading
                // plan->deadHeadRisk here reported a dead-head after every tool
                // turned off while the gates were in fact left open (2026-10-03).
                c.deadHeadRisk = c.running && !systemHasOpenPath(sysId);
                // Idle HOLDS its gates, so a re-assert still pending here is
                // dropped with the rest of its moves — the next switch-on marks
                // them again.
                forgetReassert(sysId);
                // Coast rather than cut. Only from a RUNNING blower: if it was
                // already off there's nothing to coast, and starting a timer would
                // just delay the next honest decision.
                if (c.running && !c.coasting && collectorOffDelayMs(sysId) > 0) {
                    c.coasting     = true;
                    c.coastUntilMs = _nowMs + collectorOffDelayMs(sysId);
                } else if (!c.coasting) {
                    c.running = false;
                }
                continue;
            }

            // A machine is running on this system again — whatever we were
            // coasting toward is moot.
            c.coasting = false;
            c.deadHeadRisk = plan && plan->deadHeadRisk;
            // A dead-head OFF is a safety stop: immediate, and it cancels a coast.
            // ON waits for this system's moves to drain (see update()).
            if (c.deadHeadRisk) c.running = false;

            // Plans are concatenated in system order, never interleaved — see the
            // header note. Only ACTIVE systems contribute moves; an idle one is
            // held, which is what makes coasting safe.
            if (plan)
                for (const Move& m : plan->moves) _queue.push_back(QueuedMove{sysId, m});
        }
    }

    // ── FAIL CLOSED: the brain's half (D-85, 2026-10-20) ─────────────────────
    // A board that loses its link holds its gates for the layout's closeAfterMs and then closes them (the node's half:
    // NodeLink.h FailsafeTimer). So, from the moment a link drops, that board's gates are not gates the brain can SEE
    // open — routing plans around them — and once the node will have closed them they are believed closed. Believed a
    // little EARLY: the brain notices a lost link up to kPongTimeoutMs after the node last heard it, and a gate believed
    // open after it has shut is the one belief that could start a blower into a sealed system. When the board comes back,
    // its gates are sent again, since only the brain knows where they belong.
    void trackLostBoards(uint32_t nowMs) {
        const uint32_t closeAfter = failsafeCloseMs();
        const uint32_t presumeAfter = closeAfter > nodelink::kPongTimeoutMs ? closeAfter - nodelink::kPongTimeoutMs : 0;
        bool replan = false;
        std::set<std::string> lostNow;
        for (const SystemView& sys : systemsOf(topology())) {
            for (JsonObjectConst e : sys.elements) {
                if (!_eq(e["type"], "selector")) continue;
                const std::string cid = _str(e["controllerId"]);
                if (sameBoard(cid, std::string())) continue;              // the brain's own pads do not lose the brain
                const std::string board = bareHost(cid.c_str());
                const std::string id = _str(e["id"]);
                if (_bus->onlineFor(e)) {
                    if (_lostSince.count(board)) {                        // back: send its gates where they belong
                        _reassert.insert(id);
                        _presumedClosed.erase(id);
                        replan = true;
                    }
                    continue;
                }
                lostNow.insert(board);
                if (!_lostSince.count(board)) _lostSince[board] = nowMs ? nowMs : 1;
                if (!nowMs || _presumedClosed.count(id) || nowMs - _lostSince[board] < presumeAfter) continue;
                const char* closed = _closedState(e);
                if (!closed) continue;                                    // a slider with nowhere to close stays as believed
                _hwStates[id] = closed;
                _ctrl.noteState(id, closed);                              // what the status shows
                _presumedClosed.insert(id);
            }
        }
        for (auto it = _lostSince.begin(); it != _lostSince.end();)
            if (!lostNow.count(it->first)) it = _lostSince.erase(it); else ++it;
        // A fallback that has since been closed (or never opened) is routing's again.
        for (auto it = _fallback.begin(); it != _fallback.end();) {
            JsonObjectConst sel = selectorById(*it);
            auto h = _hwStates.find(*it);
            const char* closed = sel.isNull() ? nullptr : _closedState(sel);
            const bool open = h != _hwStates.end() && !h->second.empty() && (!closed || h->second != std::string(closed));
            if (!open && !_inFlight.count(*it) && !queued(*it)) it = _fallback.erase(it); else ++it;
        }
        if (replan) ingest(_ctrl.reconcile());
    }

    // Is a gate of this system open that the brain can SEE: on a linked board, not moving, believed open?
    bool visibleOpenPath(const std::string& systemId, const std::string& except = std::string()) const {
        for (const SystemView& sys : systemsOf(topology())) {
            if (std::string(sys.id ? sys.id : "") != systemId) continue;
            for (JsonObjectConst e : sys.elements) {
                if (!_eq(e["type"], "selector")) continue;
                const std::string id = _str(e["id"]);
                if (id == except || _inFlight.count(id) || !drivable(e)) continue;
                auto it = _hwStates.find(id);
                const char* closed = _closedState(e);
                if (it == _hwStates.end() || it->second.empty()) continue;
                if (!closed || it->second != std::string(closed)) return true;
            }
        }
        return false;
    }
    bool queued(const std::string& selectorId) const {
        for (const QueuedMove& q : _queue) if (q.move.selectorId == selectorId) return true;
        return false;
    }
    // A gate the brain may move: its board is linked and it has a servo channel to itself (D-88). Everything that asks
    // "can this path be opened" asks this, so a gate that shares a channel is planned around exactly as one on a lost board.
    bool drivable(JsonObjectConst sel) const { return _bus->onlineFor(sel) && !_sharedChannel.count(_str(sel["id"])); }
    bool lastVisibleOpen(const std::string& systemId, const std::string& selectorId) const {
        return visibleOpenPath(systemId) && !visibleOpenPath(systemId, selectorId);
    }
    bool runningOrWanted(const std::string& systemId) const {
        auto it = _collectors.find(systemId);
        return it != _collectors.end() && (it->second.running || it->second.desired);
    }

    // Every pass: a system whose blower runs or is wanted, with no gate the brain can see open, gets one — toward the
    // first of its machines whose whole path is on linked boards. And a RUNNING blower with no open path at all (its last
    // one was on a board now believed closed) stops: with no gate open, the rule is no suction rather than a dead-head.
    void keepAVisiblePath() {
        for (auto& kv : _collectors) {
            const std::string& sysId = kv.first;
            CollectorState& c = kv.second;
            if (c.running && !systemHasOpenPath(sysId) && !makePending(sysId)) { c.running = false; c.coasting = false; }
            if (!(c.running || c.desired || c.manualRun) || visibleOpenPath(sysId) || liveMakePending(sysId)) continue;
            queueVisiblePath(sysId);
        }
    }
    bool liveMakePending(const std::string& systemId) const {
        for (auto& kv : _inFlight) if (kv.second.isMake && kv.second.systemId == systemId) return true;
        for (const QueuedMove& q : _queue) {
            if (q.systemId != systemId || q.move.isBreak) continue;
            JsonObjectConst sel = selectorById(q.move.selectorId);
            if (!sel.isNull() && drivable(sel)) return true;
        }
        return false;
    }
    void queueVisiblePath(const std::string& systemId) {
        auto ports = portsByMachine(topology());
        for (const std::string& mid : machineIds(topology())) {
            auto pit = ports.find(mid);
            if (pit == ports.end()) continue;
            bool here = false;
            for (const PortRef& pr : pit->second) if (pr.systemId == systemId && portEnabled(pr.port)) here = true;
            if (!here) continue;
            const ShopRouting r = routeShop(topology(), std::vector<std::string>{mid});
            // The path must be wholly on linked boards, and must OPEN something there.
            std::map<std::string, std::string> want = _hwStates;
            bool reachable = true, opens = false;
            for (const SystemView& sys : systemsOf(topology())) {
                if (std::string(sys.id ? sys.id : "") != systemId) continue;
                for (JsonObjectConst e : sys.elements) {
                    if (!_eq(e["type"], "selector")) continue;
                    const std::string id = _str(e["id"]);
                    auto st = r.states.find(id);
                    if (st == r.states.end()) continue;
                    const char* closed = _closedState(e);
                    if (closed && st->second == std::string(closed)) continue;   // only the gates this path OPENS
                    if (!drivable(e)) { reachable = false; break; }
                    want[id] = st->second;
                    opens = true;
                }
            }
            if (!reachable || !opens) continue;
            std::map<std::string, bool> running;
            for (auto& kv : _collectors) running[kv.first] = kv.second.running;
            for (const SystemPlan& p : planShopTransition(topology(), _hwStates, want, running)) {
                if (p.systemId != systemId) continue;
                for (const Move& m : p.moves) {
                    if (m.isBreak) continue;
                    // Ahead of everything, and replacing any queued move of the same gate: routing's close of this very
                    // gate would otherwise wait on this open (make-before-break) while this open waits behind it on the
                    // same board, for ever.
                    for (auto q = _queue.begin(); q != _queue.end();)
                        if (q->move.selectorId == m.selectorId) q = _queue.erase(q); else ++q;
                    _queue.push_front(QueuedMove{systemId, m});
                    _fallback.insert(m.selectorId);
                }
            }
            return;
        }
    }

    // Is an OPENING move for this system still queued or moving? The collector
    // waits for these, and only these — see update().
    bool makePending(const std::string& systemId) const {
        for (auto& kv : _inFlight) if (kv.second.isMake && kv.second.systemId == systemId) return true;
        for (const QueuedMove& q : _queue)
            if (q.systemId == systemId && !q.move.isBreak) return true;
        return false;
    }

    // Every servo selector in the systems this machine feeds, marked to be
    // commanded on the next plan whether or not we believe it is already right.
    // Mirrors reassertFor() in topology-device.js. Sliders are skipped later, by
    // planTransition, so this can stay "every selector".
    void markReassert(const std::string& machineId) {
        auto ports = portsByMachine(topology());
        auto pit = ports.find(machineId);
        if (pit == ports.end()) return;
        std::set<std::string> systems;
        for (const PortRef& pr : pit->second) if (portEnabled(pr.port)) systems.insert(pr.systemId);
        for (const SystemView& sys : systemsOf(topology())) {
            if (!systems.count(sys.id ? sys.id : "")) continue;
            for (JsonObjectConst e : sys.elements)
                if (_eq(e["type"], "selector")) _reassert.insert(_str(e["id"]));
        }
    }

    void forgetReassert(const std::string& systemId) {
        for (const SystemView& sys : systemsOf(topology())) {
            if (systemId != (sys.id ? sys.id : "")) continue;
            for (JsonObjectConst e : sys.elements)
                if (_eq(e["type"], "selector")) _reassert.erase(_str(e["id"]));
        }
    }

    // Is anything in this system open — the same test planTransition calls "not
    // sealed", asked of the gates as they actually stand. A system with no
    // selectors at all is open by construction: there is nothing there to close.
    bool systemHasOpenPath(const std::string& systemId) const {
        bool any = false;
        for (const SystemView& sys : systemsOf(topology())) {
            if (std::string(sys.id ? sys.id : "") != systemId) continue;
            for (JsonObjectConst e : sys.elements) {
                if (!_eq(e["type"], "selector")) continue;
                any = true;
                std::string id = _str(e["id"]);
                const char* closed = _closedState(e);
                auto it = _hwStates.find(id);
                // Unknown position counts as CLOSED. Nothing has been commanded,
                // so the honest answer is "we don't know", and guessing "open"
                // here is the guess that starts a blower into a sealed system.
                // "" is unknown too (a slider moved for setup, TopologyRuntime::driveLinearTo).
                if (it == _hwStates.end() || it->second.empty()) continue;
                if (!closed || it->second != std::string(closed)) return true;
            }
        }
        return !any;
    }

    // Does any machine drawing power have an enabled port in this system?
    bool machineActiveOn(const std::string& systemId) const {
        auto ports = portsByMachine(topology());
        for (const std::string& mid : _ctrl.activeMachines()) {
            auto pit = ports.find(mid);
            if (pit == ports.end()) continue;
            for (const PortRef& pr : pit->second)
                if (pr.systemId == systemId && portEnabled(pr.port)) return true;
        }
        return false;
    }

    // Open SOMETHING in this system, so a hand-started blower has somewhere to
    // pull from. Routes toward the system's first machine in document order —
    // the same choice openAPath() makes in topology-device.js, and for the same
    // reason: the only way to reach a sealed system is a layout just adopted or a
    // dead-head stop, and in neither is there a "last one served" worth keeping.
    // A system already open is left exactly as it is; idle-hold means the shop
    // rests where you left it, and reshuffling gates nobody asked about is its own
    // kind of surprise.
    void queueOpenPath(const std::string& systemId) {
        if (systemHasOpenPath(systemId)) return;
        auto ports = portsByMachine(topology());
        std::string target;
        for (const std::string& mid : machineIds(topology())) {
            auto pit = ports.find(mid);
            if (pit == ports.end()) continue;
            for (const PortRef& pr : pit->second)
                if (pr.systemId == systemId && portEnabled(pr.port)) { target = mid; break; }
            if (!target.empty()) break;
        }
        if (target.empty()) return;    // a system with no machines has nothing to open toward

        ShopRouting r = routeShop(topology(), { target });
        std::map<std::string, std::string> desired;
        for (const SystemView& sys : systemsOf(topology())) {
            if (std::string(sys.id ? sys.id : "") != systemId) continue;
            for (JsonObjectConst e : sys.elements) {
                if (!_eq(e["type"], "selector")) continue;
                std::string id = _str(e["id"]);
                auto sit = r.states.find(id);
                if (sit != r.states.end()) desired[id] = sit->second;
            }
        }
        // Through the ordinary queue, so these are make-before-break and ON still
        // waits for them — a hand start is not a shortcut past the safety rule.
        std::map<std::string, bool> running;
        for (auto& kv : _collectors) running[kv.first] = kv.second.running;
        for (const SystemPlan& p : planShopTransition(topology(), _hwStates, desired, running)) {
            if (p.systemId != systemId) continue;
            for (const Move& m : p.moves) _queue.push_back(QueuedMove{systemId, m});
        }
    }

    bool anyMakeFailed(const std::string& systemId) const {
        for (const FailedMove& f : _failed)
            if (!f.isBreak && f.systemId == systemId) return true;
        return false;
    }

    // ── CT-sensed tools (tool-sensing RFC §5.6) ────────────────────────────
    //
    // A tool with `sensor.ct` is watched by a clamp on some board rather than by
    // a plug the primary polls over HTTP. The board decides the one bit (§5.4b —
    // a CT cannot give watts, and a woodworking tool's standby is under the
    // noise floor) and reports it unsolicited; this half turns that bit into the
    // only currency the routing brain has.
    //
    // THE SENSOR ID IS THE ELEMENT ID. Deliberately, and it is the reason there
    // is no lookup table anywhere: CONFIG carries it out, SENSE echoes it back,
    // and the id that comes home is already the machine id to act on. Nothing
    // can get out of step because nothing is mapped.

    // Push every board the WHOLE list of sensors the layout gives it.
    //
    // Sent to every controller in the document, including the ones with no CT at
    // all — an empty list is how a sensor gets REMOVED, and a board that simply
    // stopped being mentioned would otherwise go on reporting a tool that the
    // layout no longer believes in.
    // THIS BOARD ANSWERS TO TWO NAMES — "" and its own controllerId — and that
    // is not a detail. Bucketing naively by the id string configured the local
    // bus TWICE on adopt: once for "" (carrying its clamps) and once for
    // "primary" (empty, because no element spells it that way), and the second
    // push silently erased the first. Found by the test below, 2026-09-15.
    //
    // bareHost() rather than ==, for NodeBus's own reason: the same board is
    // legitimately "node-1" and "node-1.local".
    bool sameBoard(const std::string& a, const std::string& b) const {
        return topo::sameBoard(a, b, _bus ? _bus->ownControllerId() : std::string());
    }

    // The shop-wide CT tuning, 0 = unset. See setSensorTuning().
    float _tripRatio  = 0.0f;
    float _minCounts  = 0.0f;
    float _clearRatio = 0.0f;

    // The layout's sensors, resolved once — see SensorPlan.h. The push serialises them per board;
    // pollSensors() reads them back by the same ids.
public:
    std::vector<PlannedSensor> sensorPlan() const {
        return planSensors(topology(), [this](const std::string& mid) { return _ctrl.machineThreshold(mid); });
    }
private:

    void pushSensorConfig() {
        if (!_bus) return;
        _nodePlugs.clear();
        const std::vector<PlannedSensor> plan = sensorPlan();
        // One bucket per BOARD, not per id. "" is this board and is pushed
        // first, so any controller id that also means this board is skipped
        // rather than overwriting what "" just sent.
        std::vector<std::string> ids;
        ids.push_back(std::string());                     // "" = this board
        for (const SystemView& sys : systemsOf(topology())) {
            for (JsonObjectConst c : sys.controllers) {
                const std::string cid = c["id"] | "";
                if (cid.empty()) continue;
                bool dup = false;
                for (const std::string& seen : ids) if (sameBoard(seen, cid)) { dup = true; break; }
                if (!dup) ids.push_back(cid);
            }
        }
        for (const std::string& cid : ids) {
            // 1536, not 512, and RESIZED AGAIN on 2026-09-17 when the tuning
            // fields landed. kMaxSensorsPerNode is 4 and a sensorId may be 48
            // chars (kMaxSensorIdLen), so a full frame is now 4 x (48-char
            // string + SIX members + object overhead) — it was three members
            // when 1024 was chosen, and doubling the member count is exactly the
            // kind of change that walks a doc off its own cliff in silence. Overflow here does not
            // fail: it SILENTLY DROPS members, and a dropped sensorId is a board
            // that is deaf to one tool while reporting nothing wrong. Same
            // failure that ate caps.ct on 2026-09-15 and would have eaten the
            // tail of the board list on 2026-09-16.
            DynamicJsonDocument doc(1536);
            JsonArray arr = doc.to<JsonArray>();
            const bool thisBoard = sameBoard(cid, std::string());

            // CLAMPS — this board's own ADC. Absent controllerId means THIS board, the same rule
            // as the bin sensor, every selector, and NodeBus itself.
            for (const PlannedSensor& p : plan) {
                if (p.kind != PlannedSensor::Kind::Clamp || !sameBoard(cid, p.board)) continue;
                JsonObject sen = arr.createNestedObject();
                sen["sensorId"] = p.id;
                sen["kind"]     = "ct";
                sen["channel"]  = p.channel;
                // OMITTED, not zeroed: an absent key means "keep your own",
                // where a present 0 is a value parseConfigFrame refuses —
                // and it refuses the WHOLE frame, so a board would end up
                // watching nothing rather than watching with old numbers.
                if (_tripRatio  != 0.0f) sen["tripRatio"]  = _tripRatio;
                if (_minCounts  != 0.0f) sen["minCounts"]  = _minCounts;
                if (_clearRatio != 0.0f) sen["clearRatio"] = _clearRatio;
            }
            // BINS on a node (2026-10-04). Only for a board that SAID it has the pad (WELCOME
            // caps.bin): a node that predates it would refuse the whole CONFIG, clamp and all. An
            // absent controllerId means THIS board, whose pin the sketch reads itself, so it is
            // never sent.
            if (!thisBoard && _bus->watchesBin(cid.c_str())) {
                for (const PlannedSensor& p : plan) {
                    if (p.kind != PlannedSensor::Kind::Bin || p.board.empty() || !sameBoard(cid, p.board)) continue;
                    if (arr.size() >= nodelink::kMaxSensorsPerNode) break;
                    JsonObject sen = arr.createNestedObject();
                    sen["sensorId"] = p.id;
                    sen["kind"]     = "bin";
                    sen["invert"]   = p.invert;
                }
            }
            // PLUGS this board polls for the brain (2026-10-03). The board that controls a tool
            // handles its plug — the owner rule is plugOwnerOf() in Shop.h, a matched pair with
            // shop.js's plugOwners(). Only for a board that SAID it can (WELCOME caps.plug): an
            // older node would refuse the whole CONFIG, clamp and all, so its plugs stay with the
            // brain. A machine with a clamp is sensed by the clamp (the plan leaves it out). And
            // the board is never THIS one — the brain polls its own plugs through
            // SmartOutletControl.
            if (!thisBoard && _bus->pollsPlugs(cid.c_str())) {
                for (const PlannedSensor& p : plan) {
                    if (p.kind != PlannedSensor::Kind::Plug || !sameBoard(cid, p.board)) continue;
                    if (arr.size() >= nodelink::kMaxSensorsPerNode) break;   // the rest stay with the brain
                    JsonObject sen = arr.createNestedObject();
                    sen["sensorId"]   = p.id;
                    sen["kind"]       = "plug";
                    sen["ip"]         = p.ip;
                    sen["plug"]       = p.tasmota ? "tasmota" : "shelly";
                    sen["thresholdW"] = p.thresholdW;
                    _nodePlugs[p.id]  = cid;
                }
            }
            // FAIL CLOSED (D-85): what this board closes if it stops hearing us. Not for this board — a brain does not lose
            // itself — and only gates the layout has calibrated, resolved exactly as a SET would be.
            DynamicJsonDocument fsDoc(1024);
            JsonObject fs;
            if (!thisBoard) {
                JsonArray close;
                for (const SystemView& sys : systemsOf(topology())) {
                    for (JsonObjectConst e : sys.elements) {
                        if (!_eq(e["type"], "selector") || !sameBoard(cid, _str(e["controllerId"]))) continue;
                        const char* closed = _closedState(e);
                        if (!closed) continue;                  // a slider with no closed position has nothing to close to
                        StaticJsonDocument<384> set;
                        if (!nodelink::buildSetFrame(set.to<JsonObject>(), 0, _str(e["id"]).c_str(), e, closed)) continue;
                        if (close.isNull()) {
                            fs = fsDoc.to<JsonObject>();
                            fs["closeAfterMs"] = failsafeCloseMs();
                            int lo, hi; servoPulseRange(lo, hi);
                            fs["minUs"] = lo; fs["maxUs"] = hi;
                            close = fs.createNestedArray("close");
                        }
                        if (close.size() >= nodelink::kMaxFailsafeGates) break;
                        JsonObject c = close.createNestedObject();
                        c["drive"]   = set["drive"];
                        if (set.containsKey("bus")) c["bus"] = set["bus"]; else c["channel"] = set["channel"];
                        if (set.containsKey("centre")) c["centre"] = set["centre"];
                        if (_eq(set["drive"], "servo")) { c["angle"] = set["angle"]; c["holdAtRest"] = set["holdAtRest"]; }
                        else c["positionMm"] = set["positionMm"];
                    }
                }
            }
            // The collector's board (piece 4): its transmitter and the blower's clamp are both on it, so with the brain gone
            // it can press the blower off and see that it went. Only then — a press with no clamp to judge it is a toggle
            // in the dark. RF numbers resolved here as rebuildPressers() resolves them for a PRESS.
            if (!thisBoard) {
                for (const PlannedSensor& p : plan) {
                    if (p.kind != PlannedSensor::Kind::Clamp || !p.onCollector || !sameBoard(cid, p.board)) continue;
                    JsonObjectConst rf = collectorRf(p.systemId);
                    if (rf.isNull() || !sameBoard(cid, collectorBoard(p.systemId))) continue;
                    if (fs.isNull()) {
                        fs = fsDoc.to<JsonObject>();
                        fs["closeAfterMs"] = failsafeCloseMs();
                        fs.createNestedArray("close");
                    }
                    JsonObject sc = fs.createNestedObject("stopCollector");
                    sc["sensorId"] = p.id;
                    sc["address"]  = rf["address"] | (int)rf::kRocklerAddress;
                    sc["data"]     = rf["data"]    | (int)rf::kRocklerData;
                    sc["tickUs"]   = rf["tickUs"]  | (int)rf::kDefaultTickUs;
                    sc["repeats"]  = rf["repeats"] | (int)rf::kDefaultRepeats;
                    break;   // one collector per board
                }
            }
            _bus->configureSensors(cid.c_str(), JsonArrayConst(arr), JsonObjectConst(fs));
        }
        _plugSig = plugCapSignature();
    }

    // Which boards can poll plugs right now, as one string. A node's capability
    // arrives in its WELCOME, which is AFTER the layout was adopted, so a push made
    // at adopt time did not know it — update() compares this against the one the
    // last push saw and pushes again when a board has joined or left.
    std::string plugCapSignature() const {
        std::string sig;
        for (const SystemView& sys : systemsOf(topology())) {
            for (JsonObjectConst c : sys.controllers) {
                const std::string cid = c["id"] | "";
                if (cid.empty() || sameBoard(cid, std::string())) continue;
                if (_bus->pollsPlugs(cid.c_str())) { sig += cid; sig += ';'; }
                if (_bus->watchesBin(cid.c_str()))  { sig += cid; sig += ":bin;"; }
            }
        }
        return sig;
    }
    std::string _plugSig;
    // machineId -> the controllerId polling its plug, as of the last push. The
    // single source for "is this plug node-polled?" — pollSensors and the sketch
    // both ask it, so they cannot disagree with what was actually sent.
    std::map<std::string, std::string> _nodePlugs;

    // Turn each CT's bit into a power reading, once per update().
    //
    // Expressed as a SYNTHETIC WATTAGE rather than a new concept, exactly as
    // setMachineManual() is, and for the identical reason: the routing brain has
    // one notion of "active", and a second one would have to be taught
    // most-recent-wins, coast-down and the dead-head rule all over again.
    //
    // ABSENT IS OFF (RFC §5.6a). A board that never reported, or has gone away
    // with the tool it is powered from, reads as off — which fails toward a
    // dusty shop rather than a collector that runs forever, and cannot
    // dead-head anything because idle leaves the gate where it is.
    void pollSensors() {
        // The same plan the push serialised, so a reading is looked up by the id we SENT.
        const std::vector<PlannedSensor> plan = sensorPlan();
        for (const PlannedSensor& p : plan) {
            if (p.kind == PlannedSensor::Kind::Clamp) {
                const char* id  = p.id.c_str();
                bool on = false; uint32_t atMs = 0;
                bool reported = _bus->senseOf(p.board.c_str(), id, on, atMs);
                if (!reported) on = false;
                // STALE IS NOT THE SAME AS OFF, and this treats it as off on purpose while the
                // distinction has nowhere to be shown: a board still answering PINGs but no longer
                // reporting is a FAULT, and when there is a UI for it this is where it gets raised.
                // Skipped entirely when nowMs is 0 — the test call sites pass a constant clock, and
                // a zero "now" would age every reading out.
                else if (_nowMs && (uint32_t)(_nowMs - atMs) > nodelink::kSenseStaleMs) {
                    on = false; reported = false;
                }

                // How long it has been on, which only the collector path needs (a spin-up grace)
                // but which is cheapest to track for both.
                uint32_t& since = _ctSince[p.id];
                if (!on) since = 0;
                else if (!since) since = _nowMs ? _nowMs : 1;

                // ── A COLLECTOR IS NOT A MACHINE ───────────────────────────
                //
                // A tool's reading answers "should the collector run"; a COLLECTOR's answers "did
                // the thing we commanded actually happen", which is a different question with a
                // different consumer. Routing a blower through setMachinePower() would reach
                // machineIndex(), find nothing, and do nothing at all — silently, which is the
                // failure mode this whole path exists to avoid. CollectorPlugState is where a
                // blower's own draw is judged, so a clamp feeds that instead.
                //
                // It matters MORE on a collector than on a tool: every way we command a blower is
                // stateless (a servo on a fob, an RF frame), so `sensor` is the only thing that can
                // say the press landed.
                if (p.onCollector) {
                    const uint32_t onFor = (on && since && _nowMs) ? (_nowMs - since) : 0;
                    // Synthetic watts, the same trick used for a manual machine: the brain has ONE
                    // notion of a running blower and a clamp that cannot give watts still has to
                    // speak it. Comfortably over kCollectorRunningW rather than equal to it, so a
                    // change to that threshold cannot silently strand a clamp.
                    setCollectorPlug(p.systemId, on ? kCollectorRunningW * 2.0f : 0.0f, reported, onFor);
                    continue;
                }
                setMachinePower(p.id, on ? manualWattsFor(_ctrl.machineThreshold(p.id)) : 0.0f, "clamp");
            } else if (p.kind == PlannedSensor::Kind::Bin) {
                // BINS a node watches. A reading only counts while it is fresh; a bin whose board
                // has gone quiet keeps its LAST verdict rather than flipping to "not full", and one
                // that never reported stays unknown (the status omits `bin`), because an unwatched
                // bin and an empty bin are different claims. An absent board is THIS board's own
                // pin: the sketch feeds it.
                if (p.board.empty() || sameBoard(p.board, std::string())) continue;
                bool full = false; uint32_t atMs = 0;
                if (!_bus->senseOf(p.board.c_str(), p.id.c_str(), full, atMs)) continue;
                if (_nowMs && (uint32_t)(_nowMs - atMs) > nodelink::kSenseStaleMs) continue;
                setBinFull(p.systemId, full);
            }
        }

        // ── PLUGS a node polls (see pushSensorConfig) ──────────────────────
        // Real watts, not a synthetic one: a plug HAS them, and the same reading
        // feeds the brain's threshold, the Live view and the plug's own
        // reachability. ABSENT IS OFF for the same reason as a clamp — a node that
        // stopped reporting reads as an idle tool, never a running one.
        for (const auto& kv : _nodePlugs) {
            float w = 0.0f; bool fault = false; uint32_t atMs = 0;
            bool reported = _bus->plugReading(kv.second.c_str(), kv.first.c_str(), w, fault, atMs);
            if (reported && _nowMs && (uint32_t)(_nowMs - atMs) > nodelink::kSenseStaleMs) reported = false;
            const bool reachable = reported && !fault;
            _nodePlugReading[kv.first] = NodePlugReading{ reachable, reachable ? w : 0.0f };
            setMachinePower(kv.first, reachable ? w : 0.0f);
        }
        // A board that joined, or left, since the last push changes who can be
        // handed a plug. Checked here because every pass already runs this.
        if (_loaded && plugCapSignature() != _plugSig) pushSensorConfig();
    }

public:
    // Is this machine's plug polled by a NODE, and what did it last say? Read by
    // the sketch so the brain stops polling that plug itself and reports the node's
    // answer as the plug's reading (and its reachability — a plug nobody can reach
    // raises a problem either way).
    struct NodePlugReading { bool reachable; float watts; };
    bool nodePlug(const std::string& machineId, NodePlugReading& out) const {
        if (_nodePlugs.find(machineId) == _nodePlugs.end()) return false;
        auto it = _nodePlugReading.find(machineId);
        out = (it == _nodePlugReading.end()) ? NodePlugReading{ false, 0.0f } : it->second;
        return true;
    }
private:
    std::map<std::string, NodePlugReading> _nodePlugReading;

    // When each clamped element's reading last went true, for the collector's
    // spin-up grace. Keyed by element id; cleared to 0 the moment it reads off.
    std::map<std::string, uint32_t>      _ctSince;

    NodeBus*                             _bus = nullptr;
    std::unique_ptr<BigJsonDocument> _doc;
    Controller                           _ctrl;
    std::deque<QueuedMove>               _queue;
    std::map<std::string, Problem>       _raised;
    std::vector<FailedMove>              _failed;
    std::set<std::string>                _sharedChannel;   // gates never moved: they share a servo channel (D-88)
    std::map<std::string, FailedMove>    _stuck;      // selectorId → its last failed move, until it next moves
    // What has actually been COMMANDED to hardware, as opposed to what the brain
    // has decided. Diverges from Controller::actuatorStates() whenever a plan is
    // superseded mid-flight; that divergence is exactly what makes re-planning
    // from here correct. See the header note.
    std::map<std::string, std::string>   _hwStates;
    // Machines switched on by hand. Held here rather than in the controller
    // because it's a device-layer concern: the brain only knows watts.
    std::set<std::string>                _manual;
    std::map<std::string, CollectorState> _collectors;   // systemId → blower
    // Which system owns the move currently in flight ("" = none). Only that
    // system's blower is held back by it.
    // The moves under way, one per board at most: selectorId → its system, its board, and whether it OPENS (see update()).
    struct InFlightMove { std::string systemId, controllerId; bool isMake; std::string toState; };
    std::map<std::string, InFlightMove>  _inFlight;
    void (*_say)(const std::string&) = nullptr;   // the shell's console, for the [TOOL] line (setSay)
    // Settling a layout loaded from nothing (settleAtBoot): systems still to settle, and their moves. Kept apart from
    // _queue because ingest() rebuilds that from scratch on every reading.
    std::set<std::string>                _settle;
    std::deque<QueuedMove>               _settleQueue;
    // Servo selectors to command on the next plan even if we BELIEVE they are
    // already right — filled on a machine's rising edge (markReassert), emptied
    // as each one's move is issued. Kept HERE rather than in one plan because
    // ingest() rebuilds the queue on every poll tick: a re-assert living only in
    // the plan that made it would be dropped by the next tick before it ran.
    std::set<std::string>                _reassert;
    std::map<std::string, uint32_t>      _lostSince;        // bareHost(board) -> when its link was first seen down (D-85)
    std::set<std::string>                _presumedClosed;   // selectors believed closed because their board closed them
    std::set<std::string>                _fallback;         // selectors opened so a blower has a gate it can see (D-85)
    std::map<std::string, std::string>   _lastMoveOnBoard;   // controllerId -> the selector last COMMANDED there (see reassertBoard)
    bool     _loaded = false;
    uint32_t _nowMs  = 0;
};

} // namespace topo
