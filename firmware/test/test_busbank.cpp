// test_busbank.cpp — the bus board's servo bank (motor/st3215/BusBank.h) against a fake bus: one move at a time, arrival,
// the stopped-short and not-answering faults, the peak load, the report, and numbering.
#include <ArduinoJson.h>
#include "../motor/st3215/BusBank.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

static int passed = 0, failed = 0;
static void ok(const char* name, bool cond, const std::string& detail = "") {
  if (cond) { passed++; printf("  ok   %s\n", name); }
  else      { failed++; printf("  FAIL %s%s%s\n", name, detail.empty() ? "" : "  — ", detail.c_str()); }
}

// A fake bus: each servo goes a fixed number of counts toward its goal per read, and reports a load while it moves.
struct FakeServo { uint16_t pos = 2048, goal = 2048; int load = 0; bool torque = false; bool positionMode = false; bool jammedAt = false; uint16_t jam = 0; int correction = 0; bool forgets = false; bool numberStuck = false; bool lateReply = false; int deaf = 0; };
struct FakeBus : busbank::Port {
  std::map<int, FakeServo> servos;   // by number; two at one number = garbled
  std::map<int, int> atNumber;       // how many answer as each number
  std::vector<std::string> log;
  bool silent = false;
  int  lost = 0;   // the next replies that go missing, whatever is asked
  bool drop() { if (lost > 0) { lost--; return true; } return false; }
  int step = 200;
  Heard ping(uint8_t id) override {
    const int n = count(id);
    return n == 0 ? Heard::None : n == 1 ? Heard::One : Heard::Garbled;
  }
  int count(int id) { auto it = atNumber.find(id); return it == atNumber.end() ? (servos.count(id) ? 1 : 0) : it->second; }
  bool read(uint8_t id, busbank::Reading& r) override {
    if (silent || drop() || !servos.count(id)) return false;
    FakeServo& s = servos[id];
    const int d = (int)s.goal - (int)s.pos;
    int stepTo = d > step ? step : d < -step ? -step : d;
    if (s.jammedAt && ((d > 0 && s.pos + stepTo > s.jam) || (d < 0 && s.pos + stepTo < s.jam))) stepTo = (int)s.jam - (int)s.pos;
    s.pos = (uint16_t)((int)s.pos + stepTo);
    r.pos = s.pos; r.moving = stepTo != 0; r.load = stepTo ? s.load : 2; r.v = 12.1f; r.temp = 30;
    return true;
  }
  bool moveTo(uint8_t id, uint16_t pos, uint16_t) override {
    if (!servos.count(id)) return false;
    servos[id].goal = pos; log.push_back("move " + std::to_string(id) + " " + std::to_string(pos)); return true;
  }
  bool torque(uint8_t id, bool on) override { if (drop() || !servos.count(id)) return false; servos[id].torque = on; return true; }
  bool positionMode(uint8_t id) override { if (drop() || !servos.count(id)) return false; servos[id].positionMode = true; log.push_back("mode " + std::to_string(id)); return true; }
  bool renumber(uint8_t from, uint8_t to) override {
    if (!servos.count(from)) return false;
    servos[to] = servos[from]; servos.erase(from); atNumber.erase(from); return true;
  }
  bool correction(uint8_t id, int& c) override { if (silent || !servos.count(id)) return false; c = servos[id].correction; return true; }
  // As ours did on the bench (2026-12-23): it reads the middle where it stands, and its GOAL register is left alone.
  bool setMiddle(uint8_t id) override {
    if (!servos.count(id)) return false;
    FakeServo& s = servos[id]; log.push_back(std::string("middle ") + std::to_string(id) + (s.torque ? " held" : " free"));
    if (s.forgets) return true;
    if (s.deaf > 0) { s.deaf--; return false; }   // never heard it
    if (!s.numberStuck) s.correction += (int)s.pos - 2048;
    s.pos = 2048; if (!s.torque) s.goal = 2048;
    return !s.lateReply;
  }
  void pause(uint32_t) override {}
};

static busbank::Ended runUntilEnd(busbank::Bank& b, uint32_t& now, uint32_t limitMs = 20000) {
  for (uint32_t t = 0; t < limitMs; t += 10) { now += 10; busbank::Ended e = b.tick(now); if (e.any) return e; }
  return busbank::Ended();
}

int main() {
  using namespace busbank;
  printf("BB1 angles and counts\n");
  // Mirrored (2026-11-25): the servo counts the other way to a PWM servo, so a bigger angle is FEWER counts.
  ok("0° is the top of the turn, next to 1°, not a whole turn away", degToCounts(0) == 4095 && degToCounts(1) == 4085);
  bool steady = true;
  for (int d = 1; d < 360; d++) { const int gap = (int)degToCounts(d - 1) - (int)degToCounts(d); if (gap < 9 || gap > 12) steady = false; }
  ok("one degree is one small step everywhere from 0 to 359", steady);
  ok("90° is a quarter turn, the PWM servo's way round", degToCounts(90) == 3072);
  ok("359° stays inside one turn", degToCounts(359) == 11 && degToCounts(400) == 1);
  ok("a reading comes back as the angle that was asked", (int)(countsToDeg(degToCounts(90)) + 0.5f) == 90
       && (int)(countsToDeg(degToCounts(270)) + 0.5f) == 270 && countsToDeg(degToCounts(0)) < 0.5f);
  ok("the far end of the turn reads as the far end", countsToDeg(0) > 359.0f && countsToDeg(0) < 360.0f);

  printf("BB1b lining up: the middle, and the check on every gate move\n");
  {
    FakeBus bus; bus.servos[4].pos = bus.servos[4].goal = 1003; bus.servos[4].torque = true; busbank::Bank b(bus);
    int counts = 0; const char* err = nullptr; uint32_t now = 1000;
    ok("where it stands becomes the middle", b.centre(4, counts, err) && bus.servos[4].pos == 2048 && counts == 1003 - 2048);
    ok("...with the servo let go first", std::count(bus.log.begin(), bus.log.end(), "middle 4 free") == 1);
    ok("...then holding where it stands, sent nowhere", bus.servos[4].torque && bus.servos[4].goal == 2048);
    ok("the middle is 180°, with half a turn either side", (int)(countsToDeg(2048) + 0.5f) == 180);
    b.want(4, 270, "valve", "closed", &counts);
    ok("a gate move with the right middle runs", !runUntilEnd(b, now).err && bus.servos[4].pos == degToCounts(270));
    const int other = counts + 5; const uint16_t before = bus.servos[4].goal;
    b.want(4, 180, "valve", "open", &other);
    const Ended e = runUntilEnd(b, now);
    ok("one with another middle is refused, and nothing turns", e.err && std::string(e.err).find("line its pointer up again") != std::string::npos && bus.servos[4].goal == before);
    ok("...in a sentence that fits a STATE", e.err && std::strlen(e.err) <= topo::nodelink::kMaxStateErrLen);
    b.want(4, 180, "__jog", "__jog");
    ok("a setup jog is not checked", !runUntilEnd(b, now).err);
  }
  {
    FakeBus bus; bus.servos[4].pos = bus.servos[4].goal = 1003; bus.servos[4].forgets = true; busbank::Bank b(bus);
    int counts = 0; const char* err = nullptr;
    ok("a servo that does not take it is an error", !b.centre(4, counts, err) && err);
    bus.servos[4].forgets = false; bus.servos[4].numberStuck = true; err = nullptr;
    ok("so is one whose number does not change: a swap could not be noticed", !b.centre(4, counts, err) && err);
    err = nullptr;
    ok("so is one that is not there", !b.centre(9, counts, err) && err);
  }

  printf("BB1c a lost reply is asked for again\n");
  {
    FakeBus bus; bus.servos[4].pos = bus.servos[4].goal = 1003; busbank::Bank b(bus);
    int counts = 0; const char* err = nullptr; uint32_t now = 1000;
    bus.lost = 2;
    ok("lining up on the first try survives two in a row", b.centre(4, counts, err) && !err);
    bus.servos[4].pos = bus.servos[4].goal = 3000; bus.servos[4].lateReply = true;
    ok("a servo that takes its middle but answers too late has still taken it", b.centre(4, counts, err) && bus.servos[4].pos == 2048);
    bus.servos[4].lateReply = false; bus.servos[4].pos = bus.servos[4].goal = 3000; bus.servos[4].deaf = 2;
    ok("one that did not hear it is told again", b.centre(4, counts, err) && bus.servos[4].pos == 2048);
    b.want(4, 270, "__jog", "__jog"); bus.lost = 2;
    ok("so does the first move", !runUntilEnd(b, now).err && bus.servos[4].pos == degToCounts(270));
    topo::nodelink::BusServoReport r[topo::nodelink::kMaxBusServos];
    bus.lost = 2;
    ok("and the report still says it answers, counting both", b.report(r) == 1 && r[0].ok && r[0].missed == 4);
    bus.silent = true;
    b.report(r);
    ok("one that is really gone still says so", !r[0].ok);
    b.want(4, 180, "__jog", "__jog");
    ok("and fails its move", runUntilEnd(b, now).err != nullptr);
  }

  printf("BB2 a move runs to arrival, in position mode, and keeps its peak\n");
  {
    FakeBus bus; bus.servos[4].load = 16; busbank::Bank b(bus);
    uint32_t now = 1000;
    ok("a move is queued", b.want(4, 270, "valve", "open") && b.busy());
    Ended e = runUntilEnd(b, now);
    ok("it arrives with no error", e.any && !e.err && std::string(e.sel) == "valve" && std::string(e.state) == "open");
    ok("...at the angle asked", bus.servos[4].pos == degToCounts(270));
    ok("the servo was put in position mode first, once", bus.log.size() >= 2 && bus.log[0] == "mode 4");
    BusServoReport r[kMaxBusServos];
    const size_t n = b.report(r);
    ok("the report has it, with its peak and one move", n == 1 && r[0].id == 4 && r[0].ok && r[0].peak == 16 && r[0].moves == 1, std::to_string(r[0].peak));
    b.want(4, 0, "valve", "closed"); runUntilEnd(b, now);
    int modes = 0; for (auto& l : bus.log) if (l == "mode 4") modes++;
    ok("...and the mode is not written again", modes == 1);
  }

  {
    // Settled a few counts past the end of the turn, the encoder reads from the other end: still there, not a turn away.
    FakeBus bus; bus.servos[4].pos = 4000; busbank::Bank b(bus);
    uint32_t now = 1000;
    b.want(4, 0, "valve", "open"); b.tick(now += 10);
    bus.servos[4].pos = bus.servos[4].goal = 3;
    Ended e = runUntilEnd(b, now);
    ok("a hair past the end of the turn counts as arrived", e.any && !e.err);
  }

  printf("BB3 one at a time\n");
  {
    FakeBus bus; bus.servos[4]; bus.servos[5]; busbank::Bank b(bus);
    uint32_t now = 0;
    b.want(4, 270, "a", "open"); b.want(5, 270, "b", "open");
    b.tick(now += 10);
    ok("the first starts", b.moving() && b.movingId() == 4);
    ok("the second has not been sent", bus.servos[5].goal == 2048);
    Ended e1 = runUntilEnd(b, now);
    ok("the first ends first", std::string(e1.sel) == "a");
    Ended e2 = runUntilEnd(b, now);
    ok("then the second runs", std::string(e2.sel) == "b" && !e2.err && bus.servos[5].pos == degToCounts(270));
    b.want(4, 10, "a", "closed"); b.want(4, 200, "a", "half");
    Ended e3 = runUntilEnd(b, now);
    ok("a second move for the same servo replaces the first", std::string(e3.state) == "half" && !b.busy());
  }

  printf("BB4 faults say why, in words\n");
  {
    FakeBus bus; bus.servos[4].jammedAt = true; bus.servos[4].jam = 2500; busbank::Bank b(bus);
    uint32_t now = 0;
    b.want(4, 270, "valve", "open");
    Ended e = runUntilEnd(b, now);
    ok("a jam ends the move stopped short", e.any && e.err && std::string(e.err).find("stopped short") != std::string::npos);
    FakeBus quiet; busbank::Bank q(quiet);
    q.want(9, 90, "v", "open");
    Ended e2 = runUntilEnd(q, now);
    ok("a servo that is not there says not answering", e2.any && e2.err && std::string(e2.err).find("not answering") != std::string::npos);
    FakeBus drop; drop.servos[4]; busbank::Bank d(drop);
    d.want(4, 270, "v", "open"); d.tick(now += 10); d.tick(now += 30);
    drop.silent = true;
    Ended e3 = runUntilEnd(d, now);
    ok("one that goes quiet mid-move says it stopped answering", e3.any && e3.err && std::string(e3.err).find("stopped answering") != std::string::npos);
    BusServoReport r[kMaxBusServos];
    d.report(r);
    ok("...and the report counts the missed reads", r[0].missed > 0 && !r[0].ok);
  }

  printf("BB5 a board knows at most six\n");
  {
    FakeBus bus; busbank::Bank b(bus);
    bool all = true; for (int id = 2; id < 8; id++) all = all && b.want((uint8_t)id, 90, "g", "s");
    ok("six numbers are fine", all);
    ok("a seventh is refused", !b.want(8, 90, "g", "s"));
  }

  printf("BB6 numbering\n");
  {
    FakeBus bus; busbank::Bank b(bus);
    ok("nothing new: none", b.findNew() == Port::Heard::None);
    bus.servos[1];
    ok("one new: one", b.findNew() == Port::Heard::One);
    const char* err = nullptr;
    ok("it takes number 12", b.assign(12, err) && bus.servos.count(12) && !bus.servos.count(1));
    bus.servos[1]; bus.atNumber[1] = 2;
    ok("two new at once: garbled", b.findNew() == Port::Heard::Garbled);
    ok("...and assign refuses, saying so", !b.assign(13, err) && std::string(err).find("more than one") != std::string::npos);
    bus.atNumber.erase(1);
    ok("a number already answering is refused", !b.assign(12, err) && std::string(err).find("already") != std::string::npos);
    uint8_t ids[8]; const size_t n = b.scan(ids, 8);
    ok("scan lists who answers", n == 2 && ids[0] == 1 && ids[1] == 12);
    ok("reset gives a servo back number 1", b.reset(12) && bus.servos.count(1));
  }

  printf("\n%d/%d passed%s\n", passed, passed + failed, failed ? (", " + std::to_string(failed) + " FAILED").c_str() : "");
  return failed ? 1 : 0;
}
