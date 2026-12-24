// =============================================================================
// st3215_bench.cpp — a serial console for ONE bus servo on a bench.
//
// This is not part of DustGate. It is the smallest program that can answer the
// only questions worth asking on the day a bus servo first arrives:
//
//     is anything answering?     scan
//     at what id, at what baud?  scan / baud
//     does it move?              move 2048
//     does it stop?              stop
//     can I turn it by hand?     torque off
//     what does it think?        read / watch
//
// WHY A SEPARATE PROGRAM. There is no gate, no topology, no WiFi and no node
// here — nothing that has to be configured before a shaft turns. A first-contact
// bug should be a bug in ONE screenful of code, not somewhere in a program that
// also joins a network and serves an Angular bundle.
//
// NOTHING MOVES UNLESS YOU TYPE IT. Boot enables no torque and writes no
// register: a servo bolted to a half-built slider must not lurch because a board
// reset. `torque on` is a command like any other.
//
// Build and flash (this is the only env that defines the bus pins):
//     PLATFORMIO_CORE_DIR=~/.platformio-pioarduino pio run -e xiao_c5_bus_bench -t upload
//     PLATFORMIO_CORE_DIR=~/.platformio-pioarduino pio device monitor -e xiao_c5_bus_bench
//
// ⚠️ Through Seeed's Bus Servo Driver Board only: it buffers the bus at 3.3 V (boards/xiao_c5.h,
// "THE DRIVER BOARD"). This part is not 5V tolerant, so never wire a servo lead straight to a pad.
// =============================================================================

#include <Arduino.h>
#include <stdarg.h>          // the suite's check()/meas() formatting
#include "../config.h"
#include "../motor/st3215/ST3215Bus.h"

static ST3215Bus bus;

// The id every command uses when it isn't given one. 1 is the factory default
// on every Feetech servo I have read about, which is also why a bus with two
// virgin servos on it cannot work until one of them is renumbered.
static uint8_t  target   = 1;
static uint32_t busBaud  = ST_DEFAULT_BAUD;

// `watch` streams until a key is pressed; loop() owns the timer so the watchdog
// keeps getting petted.
static bool     watching = false;
static uint32_t nextTick = 0;

// -----------------------------------------------------------------------------
// Printing
// -----------------------------------------------------------------------------

static void printState();   // defined below, next to the other readouts

static void banner() {
    Serial.println();
    Serial.println(F("ST3215 bench — one servo, one wire, no gate."));
    Serial.printf("  bus: TX D6/GPIO%d  RX D7/GPIO%d  @ %lu baud, %s-endian\n",
                  PIN_SERVO_BUS_TX, PIN_SERVO_BUS_RX,
                  (unsigned long)busBaud, bus.isLittleEndian() ? "little" : "big");
    Serial.printf("  target id: %u\n", target);
    // Ask the servo rather than claiming anything: mode and angle limits live in
    // its EEPROM and outlive any number of board resets, so "fresh boot" says
    // nothing about what state it is in.
    printState();
    Serial.println(F("  type `help`"));
}

// Printed in small pieces with a flush between: the USB serial port dropped the tail of the whole help in one print once
// it grew past its buffer (bench 2026-11-01, cut off mid-word after `setid`).
static void printSlowly(const char* s) {
    const size_t n = strlen(s);
    for (size_t at = 0; at < n; at += 128) {
        Serial.write(reinterpret_cast<const uint8_t*>(s) + at, min((size_t)128, n - at));
        Serial.flush();
        delay(2);
    }
    Serial.println();
}

static void help() {
    printSlowly(
        "\n"
        "  scan [hi]        ping every id from 0 to hi (default 20)\n"
        "  sweep [hi]       scan at every plausible baud, both pin orders, and stay on what works\n"
        "  pins             which pad is TX and which is RX right now\n"
        "  selftest         loop TX to RX inside the chip — proves the UART with no servo at all\n"
        "  selftest wire    the same, through a jumper from D6 to D7 (XIAO out of the board)\n"
        "  blast [s]        transmit continuously so a meter or scope can see the pin\n"
        "  continuity       DC test of the same jumper, no UART — is the wire even on?\n"
        "  swap             flip them, and reopen\n"
        "  baud <n>         reopen the bus at another rate (factory is 1000000)\n"
        "  id <n>           which servo the commands below talk to\n"
        "  ping             is it there, and what is its status byte\n"
        "  read             position, speed, load, volts, temp, moving\n"
        "  watch            stream `read` until you press a key\n"
        "  dump <addr> <n>  raw registers as hex — the map is unverified, so start here\n"
        "\n"
        "  torque on|off    off frees the shaft; nothing is held\n"
        "  move <pos> [spd] 0..4095 over one turn in mode 0; speed is steps/s, 0 = flat out\n"
        "  stop             goal := where it is right now, and it stays powered\n"
        "  centre           move 2048\n"
        "  mode 0|3         0 = position (one turn), 3 = multi-turn step\n"
        "  limits off|turn  off = both angle limits to 0, which is what UNLOCKS multi-turn\n"
        "  mturn <n> [spd]  goal in counts past one turn, signed. 4096 counts = one turn\n"
        "  stepmode on|off  mode 3 + limits 0, the documented way to step indefinitely\n"
        "  step <n>         in stepmode: a NUMBER OF STEPS, signed. Not a position\n"
        "  zero             reset the tracked across-turns position to 0 (it wraps; we count)\n"
        "  stepdump <n> [ms]  step, and stream the raw position through the move — what does it DO?\n"
        "  timeit <pos> [spd]  move there and time it, in counts/s and rpm — measures what 46 means\n"
        "  stallhome <+1|-1> [limit%] [spd] [n] [backoff mm]\n"
        "                   stepmode: seat against a hard stop at a capped torque (25%), then n times (10) back off\n"
        "                   (20 mm) and drive in again; prints the spread. A switchless datum test. TURNS.\n"
        "\n"
        "  suite            run every check, print PASS/FAIL and a baseline. THE SHAFT TURNS.\n"
        "\n"
        "  home             go to the servo's centre (2048); a valve's encoder is absolute, no sweep needed\n"
        "  sethome          make where the shaft is NOW the servo's centre (saved in it; checks it took)\n"
        "  setid <n>        renumber the servo (saved in it); refuses a number already answering\n"
        "  servobaud <rate> change the SERVO's own baud (saved in it), then reopen the bus at it\n"
        "  cycle <a> <b> [n] [spd]  swing a..b n times (default 5): peak load, current, volts per move. TURNS.\n"
        "  linktest [n] [work]      n reads (default 1000), counting failures; `work` swings the servo meanwhile\n"
        "\n"
        "  w8 <addr> <v>    poke a byte    (careful: EEPROM writes below 40 persist)\n"
        "  w16 <addr> <v>   poke a word\n"
        "  endian lo|hi     16-bit byte order, if the numbers come back nonsense\n"
        "  trace on|off     every frame in both directions, as hex\n");
}

static void fail(const char* what) {
    const char* why = bus.lastError();
    // An empty reason is itself a bug — something failed and then a later
    // successful transaction cleared the record before we printed it. Say so
    // rather than printing "failed: " and leaving the reader to guess.
    Serial.printf("  %s failed: %s\n", what, (why && *why) ? why : "(reason already overwritten — retry)");
}

/** The servo's status byte, spelled out. 0 is a healthy reply. */
static void printErrBits(uint8_t err) {
    if (!err) { Serial.println(F("  status: ok")); return; }
    Serial.printf("  status: 0x%02X —", err);
    if (err & 0x01) Serial.print(F(" voltage"));
    if (err & 0x02) Serial.print(F(" angle"));
    if (err & 0x04) Serial.print(F(" overheat"));
    if (err & 0x08) Serial.print(F(" range"));
    if (err & 0x10) Serial.print(F(" checksum"));
    if (err & 0x20) Serial.print(F(" overload"));
    if (err & 0x40) Serial.print(F(" instruction"));
    Serial.println();
}

/** Feetech puts the sign of speed in bit 15, not in two's complement. */
static int16_t signedField(uint16_t raw) {
    int16_t mag = (int16_t)(raw & 0x7FFF);
    return (raw & 0x8000) ? (int16_t)-mag : mag;
}

/**
 * LOAD is not the same shape as speed: 10-bit magnitude, direction in bit 10.
 *
 * Read as a bit-15 field it looks like a servo straining — a bare shaft idling
 * reported "1056", which is 0x420: the direction bit and a magnitude of 32, or
 * about 3%. That misreading had us hunting a supply sag that was never there
 * (2026-08-26).
 */
static int16_t signedLoad(uint16_t raw) {
    int16_t mag = (int16_t)(raw & 0x03FF);
    return (raw & 0x0400) ? (int16_t)-mag : mag;
}

// -----------------------------------------------------------------------------
// Where the shaft actually is, across turns
//
// IN STEP MODE, REGISTER 56 IS NOT A POSITION AT ALL — it counts DOWN the steps
// still to go. First clean mode-3 trace, 2026-08-28: `stepdump 12288 15000`
// wrote 0xB000 and the register read 0xB000 on the first sample, then fell
// monotonically to 0x8004 over 8.5 s. Strip bit 15 and that is 12288 -> 4: the
// commanded step count, retiring at ~1500 counts/s, which is exactly the speed
// asked for. Bit 15 stayed set the whole way, mirroring the command's direction.
//
// Two things follow, and they matter more than the register does:
//   - MULTI-TURN WORKS. Three full turns in one command, no wrap, no clamp.
//   - THERE IS NO ABSOLUTE POSITION IN STEP MODE. Nothing here tells you where
//     the shaft IS, only how much of the last command is left. Which settles the
//     endstop question for the slider the hard way — see the calibration doc.
//
// CONFIRMED 2026-08-28, second trace: `step 4096` after the 12288 run read
// 0x9003 on its first sample — the new command's count, not a continuation —
// and fell to 0x8003. So it is a per-command remaining counter, and it CARRIES
// THE REMAINDER: 4096 asked with 3 still outstanding showed 4099. Nothing is
// dropped between commands, which is what makes commanded distance a sound
// basis for tracking the slider.
//
// It settles a few counts short of zero rather than reaching it (3 and 4 across
// two runs). Arrival is "the count stopped falling", never "the count is 0".
//
// This file's signed decoder renders all of it as sign-magnitude, so the trace
// above prints as -12288 climbing to -4. That is the DISPLAY, not the meaning.
// Read the magnitude.
//
// In mode 0 the same register is an ordinary 0..4095 position and everything
// above is irrelevant. `origin` is a mode-0 convenience: `zero` remembers where
// you started so a reading can be shown relative to it.
// -----------------------------------------------------------------------------
static int32_t origin = 0;

/** The signed reading: sign-magnitude, and in step mode it spans turns. */
static int32_t circlePos(uint16_t raw) { return signedField(raw); }

static void trackPosition(uint16_t) { /* the servo counts; nothing to do here */ }

/** Mode and torque, in words. Every state-reporting line prints these. */
static void printState() {
    uint8_t mode = 255, torque = 255;
    bool haveMode   = bus.read8(target, ST_REG_MODE, &mode);
    bool haveTorque = bus.read8(target, ST_REG_TORQUE_ENABLE, &torque);
    if (!haveMode && !haveTorque) { Serial.println(F("  (couldn't read mode/torque)")); return; }

    Serial.printf("  mode %s   torque %s\n",
        !haveMode ? "?" : mode == 0 ? "0 (position, one turn)"
                        : mode == 1 ? "1 (wheel)"
                        : mode == 2 ? "2 (PWM open loop)"
                        : mode == 3 ? "3 (step / multi-turn)" : "?",
        !haveTorque ? "?" : torque ? "on" : "OFF — nothing will move");
}

// -----------------------------------------------------------------------------
// Commands
// -----------------------------------------------------------------------------

/** Ping every id up to `hi`, printing only what answers. Returns how many did. */
static uint8_t scanQuiet(uint8_t hi) {
    uint8_t found = 0;
    for (uint8_t id = 0; id <= hi; id++) {
        uint8_t err = 0;
        if (bus.ping(id, &err)) {
            Serial.printf("  id %-3u answered (status 0x%02X)\n", id, err);
            found++;
        }
        // Also the yield that keeps the idle task fed through a long hunt.
        delay(2);
    }
    return found;
}

/**
 * The whole search space, when nothing answers and you don't know why.
 *
 * A silent bus has three ordinary causes and they are indistinguishable from the
 * console: the baud is wrong, the pins are the other way round, or nothing is
 * listening. This walks the first two — every plausible rate, both pin orders —
 * and leaves the bus configured on whatever worked. Then the remaining silence
 * means the third, and that is a meter question, not a firmware one.
 */
static void doSweep(uint8_t hi) {
    static const uint32_t kBauds[] = { 1000000, 500000, 250000, 128000, 115200, 76800, 57600, 38400, 19200, 9600 };

    for (uint8_t order = 0; order < 2; order++) {
        for (uint8_t b = 0; b < sizeof(kBauds) / sizeof(kBauds[0]); b++) {
            bus.begin(kBauds[b], order == 1);
            Serial.printf("  %lu baud, %s pins ... ", (unsigned long)kBauds[b],
                          order ? "swapped" : "normal");
            uint8_t found = scanQuiet(hi);
            if (!found) { Serial.println(F("nothing")); continue; }

            busBaud = kBauds[b];
            Serial.printf("  ^ that one. Bus left at %lu baud, %s pins (TX GPIO%d, RX GPIO%d).\n",
                          (unsigned long)busBaud, bus.swapped() ? "swapped" : "normal",
                          bus.txPin(), bus.rxPin());
            return;
        }
    }

    // Back to where we started, so a failed sweep leaves nothing behind.
    bus.begin(busBaud, false);
    Serial.println(F("  nothing answered at any rate, either way round.\n"
                     "  That is now a wiring question, not a settings one — see\n"
                     "  docs/archive/WIRING.md#7-the-slider--st3215-bus-and-endstops section 5."));
}

/**
 * Prove the UART before blaming the bus.
 *
 * Three layers, and each one only means something if the one before it passed:
 *
 *   1. INSIDE THE CHIP — TX tied to RX in silicon. Passing means the peripheral,
 *      the baud and this program's framing are all sound, and every remaining
 *      suspect is outside the board.
 *   2. AT THE PADS — the same test with a wire from D6 to D7 (XIAO out of its
 *      socket). Passing means both pads are really the UART, and the numbers in
 *      the board header are right.
 *   3. THE BUS ITSELF — that is `scan`, and it is only worth running once 1 and
 *      2 pass.
 *
 * A servo that answers nothing tells you nothing about which of the three is
 * broken, which is the whole reason this exists.
 */
static void doSelfTest(bool internal) {
    Serial.println(internal
        ? F("  looping TX back to RX inside the chip...")
        : F("  expecting a wire from D6 to D7 (XIAO out of the servo board)..."));

    if (internal && !bus.loopback(true)) {
        Serial.println(F("  the chip refused internal loopback — that itself is a finding"));
        return;
    }

    bus.clearEchoSeen();
    uint8_t err = 0;
    bus.ping(target, &err);          // the reply is beside the point; the ECHO is the test
    bool heard = bus.echoSeen();

    if (internal) bus.loopback(false);

    if (heard) {
        Serial.printf("  PASS — what we sent came back%s.\n", internal ? " inside the chip" : " through the pads");
        if (internal) Serial.println(F("  So the UART, the baud and the framing are fine. Try `selftest wire` next."));
        else          Serial.println(F("  So both pads are live and the header's pin numbers are right."));
    } else {
        Serial.printf("  FAIL — nothing came back%s.\n", internal ? " inside the chip" : "");
        if (internal) Serial.println(F("  Nothing past this point is worth debugging: the UART is not doing its job."));
        else          Serial.println(F("  Either the wire is not on D6/D7, or those pads are not this UART.\n"
                                       "  `swap` and try again; if that also fails, the pin numbers are wrong."));
    }
}

/**
 * Continuity between the two pads, with no UART involved at all.
 *
 * `selftest wire` failing tells you the pads did not carry a 1 Mbps frame, and
 * that has two very different causes: the jumper is not making contact, or the
 * UART is not really on those pads. This separates them by driving one pad from
 * plain GPIO and reading the other — DC levels, no timing, nothing to get wrong.
 *
 * Both pads go back to the UART afterwards.
 */
static void doContinuity() {
    const int tx = bus.txPin(), rx = bus.rxPin();
    Serial.printf("  driving GPIO%d, reading GPIO%d — wire them together first\n", tx, rx);

    pinMode(tx, OUTPUT);
    pinMode(rx, INPUT_PULLDOWN);
    digitalWrite(tx, HIGH); delay(5);
    bool high = digitalRead(rx);
    digitalWrite(tx, LOW);  delay(5);
    bool low  = digitalRead(rx);

    // Whatever happens, leave the bus usable.
    bus.begin(busBaud, bus.swapped());

    if (high && !low) {
        Serial.println(F("  PASS — the two pads are connected.\n"
                         "  So the wire is fine and the UART is not reaching them: that is a firmware\n"
                         "  or core problem, not a bench one."));
    } else if (!high && !low) {
        Serial.println(F("  FAIL — the reading pad never went high. The jumper is not making contact\n"
                         "  (castellated pads need a header pin or real pressure), or it is on the\n"
                         "  wrong two pads. D6 and D7 are the two nearest the USB connector's far end."));
    } else {
        Serial.printf("  ODD — high:%d low:%d. Something else is driving GPIO%d.\n", high, low, rx);
    }
}

/**
 * Talk continuously so a meter or a scope can see it.
 *
 * A DMM on the TX pad reads ~3.3 V idle and visibly lower while this runs; a
 * scope sees the frames. It is the only way to answer "is anything coming out
 * of that pin at all" without another board to listen with.
 */
static void doBlast(uint32_t seconds) {
    Serial.printf("  streaming on GPIO%d for %lus.\n"
                  "  Meter DC, black on GND, red on the pad: ~3.3 V idle, and clearly\n"
                  "  lower (roughly 1.5-2.5 V) while this runs. Then meter the same signal\n"
                  "  where it ARRIVES — the servo connector — and see if the board passed it on.\n",
                  bus.txPin(), (unsigned long)seconds);
    bus.stream(target, seconds * 1000);
    Serial.println(F("  done"));
}

static void doScan(uint8_t hi) {
    Serial.printf("  scanning 0..%u at %lu baud\n", hi, (unsigned long)busBaud);
    uint8_t found = 0;
    for (uint8_t id = 0; id <= hi; id++) {
        uint8_t err = 0;
        if (bus.ping(id, &err)) {
            Serial.printf("  id %-3u answered (status 0x%02X)\n", id, err);
            found++;
        }
        delay(2);   // the bus is shared; give a slow part time to let go of it
    }
    if (!found) {
        Serial.println(F("  nothing answered.\n"
                         "  `sweep` tries every baud both pin orders — do that before reaching\n"
                         "  for the meter. A servo that has been configured before keeps whatever\n"
                         "  rate it was given, and a silent bus cannot say which of the two it is."));
    }
}

static void doRead() {
    uint16_t pos = 0, spd = 0, load = 0, cur = 0;
    uint8_t  volt = 0, temp = 0, moving = 0;

    if (!bus.read16(target, ST_REG_PRESENT_POS, &pos))        { fail("read position"); return; }
    bus.read16(target, ST_REG_PRESENT_SPEED, &spd);
    bus.read16(target, ST_REG_PRESENT_LOAD, &load);
    bus.read8 (target, ST_REG_PRESENT_VOLTAGE, &volt);
    bus.read8 (target, ST_REG_PRESENT_TEMP, &temp);
    bus.read8 (target, ST_REG_MOVING, &moving);
    bus.read16(target, ST_REG_PRESENT_CURRENT, &cur);

    trackPosition(pos);
    // Decode the sign before doing arithmetic on it: raw 35665 is 0x8B51, which
    // is -2897, and printing it as 35665 "degrees 3134" is how that got missed.
    int32_t signedPos = circlePos(pos);
    int32_t deg = ((signedPos % 4096) + 4096) % 4096 * 360 / 4096;
    Serial.printf("  id %u  pos %+5ld (%3ld deg)  speed %5d  load %5d  %4.1fV  %u C  %s\n",
                  target, (long)signedPos, (long)deg,
                  signedField(spd), signedLoad(load),
                  volt / 10.0f, temp, moving ? "MOVING" : "still");
    // The state that silently decides whether a goal does anything at all. It
    // is on this line because a mode left over from an experiment ten minutes
    // ago looks exactly like a servo that has stopped working.
    printState();

    // The register wraps, so this is the only running total of where the shaft
    // is. `zero` resets it; a power cycle of the servo invalidates it.
    if (origin != 0) {
        Serial.printf("  since `zero`: %+ld counts = %+.2f turns\n",
                      (long)(signedPos - origin), (signedPos - origin) / 4096.0f);
    }
    if (cur) Serial.printf("  current %u (units per the register map, unconfirmed)\n", cur);
}

/**
 * Multi-turn goals, and the angle limit that has to come off first.
 *
 * Mode 3 alone is not enough: the servo still honours MIN_ANGLE/MAX_ANGLE, which
 * ship as 0..4095 — one turn — so a goal beyond that is clamped and the shaft
 * stops at the end of its first revolution looking like mode 3 does not work.
 * Both limits at zero is what means "no limit" on this family.
 *
 * ⚠️ EEPROM, and it persists. `limits turn` puts them back.
 */
static void doLimits(bool off) {
    if (!bus.writeEeprom16(target, ST_REG_MIN_ANGLE, 0))                  { fail("min angle"); return; }
    if (!bus.writeEeprom16(target, ST_REG_MAX_ANGLE, off ? 0 : ST_POS_MAX)) { fail("max angle"); return; }

    uint16_t lo = 0, hi = 0;
    bus.read16(target, ST_REG_MIN_ANGLE, &lo);
    bus.read16(target, ST_REG_MAX_ANGLE, &hi);
    Serial.printf("  angle limits now %u..%u — %s\n", lo, hi,
                  (lo == 0 && hi == 0) ? "multi-turn travel is unlocked"
                                       : "one turn, the factory setting");
}

/**
 * A goal beyond one turn. 4096 counts per revolution, sign in bit 15.
 *
 * Feetech puts the sign of a 16-bit field in its top bit rather than using two's
 * complement, so -4096 is 0x9000 and not 0xF000. Whether PRESENT_POSITION reads
 * back the same way is not documented anywhere I can reach — `read` prints both
 * interpretations past one turn so the bench can settle it.
 */
static void doMTurn(long counts, long speed) {
    if (counts > 32767)  counts = 32767;
    if (counts < -32767) counts = -32767;
    uint16_t raw = (uint16_t)labs(counts);
    if (counts < 0) raw |= 0x8000;

    if (!bus.moveTo(target, raw, speed >= 0 ? (uint16_t)speed : 0)) { fail("mturn"); return; }
    Serial.printf("  goal %ld counts (%.2f turns) sent as 0x%04X\n",
                  counts, counts / 4096.0f, raw);
}

/**
 * Move, and time it — because "counts per second" is a claim, not a measurement.
 *
 * GOAL_SPEED is documented as encoder counts per second, 4096 to the turn. This
 * drives a known distance, times the arrival and divides. If the number that
 * comes back is the number that was asked for, the unit is settled for this part
 * and the slider's feed rates can be worked out on paper instead of by feel.
 *
 * It measures the WHOLE move, ramps included, so a short hop reads slower than
 * the setting — that is the acceleration register (41) doing its job, not a
 * disagreement. Give it a long travel for a fair figure.
 */
/** What a settle attempt found out. `ms` excludes the stillness we waited for. */
struct Settle {
    bool     arrived;      // within the deadband of the goal, and stopped there
    bool     stalled;      // stopped somewhere else and stayed
    uint32_t ms;
    uint16_t from;
    uint16_t pos;
};

/** The deadband this part actually settles inside. Measured, not assumed. */
static const int16_t kCloseEnough = 8;

/**
 * Drive to `goal` and wait for it to mean something.
 *
 * ARRIVAL IS A POSITION QUESTION, NOT A FLAG QUESTION. This polled MOVING
 * (register 66) once; that flag read "still" on a servo demonstrably mid-travel
 * (2026-08-26), and a flag that lies about motion turns a timing measurement
 * into a random number. Watch the position instead.
 *
 * TWO MOMENTS LOOK EXACTLY LIKE A STALL AND ARE NOT, both of which produced a
 * false "stopped short" the same day: the instant after a goal is written and
 * before the servo accelerates, and the turnaround of a reversed move, where
 * velocity passes through zero. Hence a start grace and a stillness threshold
 * long enough that only a real stop clears them. The eventual MotorDriver needs
 * this same logic, for these same reasons.
 */
static Settle settleAt(uint16_t goal, long speed, uint32_t timeoutMs = 15000) {
    Settle r = { false, false, 0, 0, 0 };
    if (!bus.read16(target, ST_REG_PRESENT_POS, &r.from)) return r;

    const uint32_t kStartGraceMs = 1000;
    const uint32_t kQuietMs      = 300;

    // ONE BLOCK WRITE, not a speed write followed by a position write. See
    // ST3215Bus::moveTo — a standalone GOAL_SPEED is ignored and every move runs
    // at the servo's maximum.
    uint32_t started = millis();
    if (!bus.moveTo(target, goal, speed >= 0 ? (uint16_t)speed : 0)) return r;

    uint32_t deadline   = started + timeoutMs;
    uint16_t last       = r.from;
    uint32_t lastChange = started;
    bool     everMoved  = false;

    while ((int32_t)(millis() - deadline) < 0) {
        delay(15);
        uint16_t now = 0;
        if (!bus.read16(target, ST_REG_PRESENT_POS, &now)) continue;
        trackPosition(now);
        if (now != last) { last = now; lastChange = millis(); everMoved = true; }

        bool stillEnough = (millis() - lastChange) >= kQuietMs;
        if (!stillEnough) continue;
        if (abs((int32_t)now - (int32_t)goal) <= kCloseEnough) { r.arrived = true; break; }
        if (everMoved || (millis() - started) > kStartGraceMs)  { r.stalled = true; break; }
    }

    r.ms = millis() - started - ((r.arrived || r.stalled) ? kQuietMs : 0);
    bus.read16(target, ST_REG_PRESENT_POS, &r.pos);
    return r;
}

/** counts/s over a settle, or 0 if it was too short to mean anything. */
static float measuredCps(const Settle& s) {
    long travelled = (long)s.pos - (long)s.from;
    if (s.ms < 50 || travelled == 0) return 0;
    return fabsf(travelled) * 1000.0f / s.ms;
}

static void doTimeIt(uint16_t goal, long speed) {
    Settle s = settleAt(goal, speed);
    Serial.printf("  %u -> %u = %ld counts in %.2fs\n",
                  s.from, s.pos, (long)s.pos - (long)s.from, s.ms / 1000.0f);

    float cps = measuredCps(s);
    if (cps > 0) {
        Serial.printf("  measured %.0f counts/s = %.2f rev/s = %.1f rpm", cps, cps / 4096.0f, cps * 60.0f / 4096.0f);
        if (speed > 0) Serial.printf("  (asked for %ld)", speed);
        Serial.println();
    }
    if (s.stalled) {
        uint16_t load = 0; uint8_t volt = 0;
        bus.read16(target, ST_REG_PRESENT_LOAD, &load);
        bus.read8(target, ST_REG_PRESENT_VOLTAGE, &volt);
        Serial.printf("  STOPPED SHORT of %u and stayed there. load %d, %.1fV\n",
                      goal, signedLoad(load), volt / 10.0f);
        printState();
    } else if (!s.arrived) {
        Serial.println(F("  ...still moving at the timeout — very slow, or creeping"));
    }
}

/**
 * Stepping mode, set up the way the vendor documentation actually describes it.
 *
 * Three things have to be true at once, and we had never had all three: mode 3,
 * both angle limits at zero, and — the one nothing in firmware can do — the
 * servo restarted since. EEPROM settings on these parts are documented as taking
 * effect at startup, and every attempt so far changed the mode on a servo that
 * was already running.
 */
static void doStepMode(bool on) {
    // All three of these are EEPROM, so all three go through the lock. Writing
    // them plainly is what made every previous attempt evaporate on restart.
    // Short-circuit and report WHICH one, keeping the reason: the non-short-
    // circuit version ran all three, and the last one's success wiped the error
    // string, printing "stepmode failed:" with nothing after it.
    if (!bus.writeEeprom8(target, ST_REG_MODE, on ? 3 : 0))                    { fail("mode write"); return; }
    if (!bus.writeEeprom16(target, ST_REG_MIN_ANGLE, 0))                       { fail("min angle write"); return; }
    if (!bus.writeEeprom16(target, ST_REG_MAX_ANGLE, on ? 0 : ST_POS_MAX))     { fail("max angle write"); return; }

    uint8_t mode = 255; uint16_t lo = 1, hi = 1;
    bus.read8(target, ST_REG_MODE, &mode);
    bus.read16(target, ST_REG_MIN_ANGLE, &lo);
    bus.read16(target, ST_REG_MAX_ANGLE, &hi);
    Serial.printf("  mode %u, limits %u..%u — written through the EEPROM lock and verified\n", mode, lo, hi);
    if (on) Serial.println(F("  Power-cycle the servo, then `read` to confirm it comes back in MODE 3.\n"
                             "  It comes back with TORQUE OFF — `torque on` first, or nothing moves.\n"
                             "  Then `step 4096` — a number of steps, not a position."));
    else    Serial.println(F("  back to position mode, one turn"));
}

/**
 * Refuse a stepping command unless the servo is actually in stepping mode.
 *
 * See doStep() — the failure this prevents is silent and convincing.
 */
static bool requireStepMode(const char* what) {
    uint8_t mode = 255;
    if (!bus.read8(target, ST_REG_MODE, &mode)) { fail("mode read"); return false; }
    if (mode == 3) return true;
    Serial.printf("  %s needs mode 3; the servo is in mode %u, where register 42 is a\n"
                  "  POSITION and a step count masks down to something arbitrary.\n"
                  "  Sequence: 'stepmode on', power-cycle the servo, then %s.\n",
                  what, mode, what);
    return false;
}

/**
 * A number of STEPS, not a position — that is what register 42 means in mode 3.
 * Bit 15 carries the direction.
 *
 * ONLY IN MODE 3. In mode 0 that same register is a position, and a step count
 * with bit 15 set lands somewhere the servo never meant to go: `stepdump 12288`
 * on 2026-08-28 sent 0xB000 to a mode-0 servo, which took the low twelve bits,
 * read position 0, and drove smoothly to +4. It looks exactly like a servo that
 * ignores the step count. It also explains the two earlier readings this file
 * used to call unexplained — `step 4096` twice ending at +4 is 0x9000 masked to
 * zero, both times.
 *
 * So this refuses to run outside mode 3 rather than producing a plausible trace
 * of the wrong thing. The trap is easy to fall into on purpose: `suite` restores
 * mode 0 when it finishes, so the very next `step` is in the wrong mode.
 *
 * BIT 15 SET TURNS THE SHAFT CLOCKWISE VIEWED FROM THE BACK OF THE MOTOR
 * (observed 2026-08-28), which in the intended slider layout drives the carriage
 * to the RIGHT — away from home, since home is always the user's left. So a
 * positive step count here means "further from the datum", and that is the sign
 * convention the driver should keep.
 *
 * CAVEAT WORTH ITS LINE: the motor mount does not exist yet. The bit-to-rotation
 * fact is a property of the servo and will hold; the rotation-to-carriage fact is
 * a property of a mount and a rack that have not been built, and a pinion on the
 * far side of the rack reverses it. Re-check the second half once there is
 * something to bolt the servo to — the homing sweep already detects a backwards
 * motor, so a flip is a wiring-class annoyance, not a redesign.
 */
static void doStep(long steps) {
    if (!requireStepMode("step")) return;
    uint16_t before = 0;
    bus.read16(target, ST_REG_PRESENT_POS, &before);

    uint16_t raw = (uint16_t)labs(steps);
    if (raw > 32767) raw = 32767;
    if (steps > 0) raw |= 0x8000;
    if (!bus.moveTo(target, raw, 1500)) { fail("step"); return; }

    Serial.printf("  %ld steps sent as 0x%04X, bit 15 %s. Register 56 was reading %ld\n"
                  "  (steps left from the previous command) — poll `read`, or use `stepdump`\n"
                  "  to watch this one retire.\n",
                  steps, raw, (raw & 0x8000) ? "set" : "clear",
                  (long)(before & 0x7FFF));
}

/**
 * Issue a step and stream the RAW position while it runs.
 *
 * Three readings have now implied three different models of what
 * PRESENT_POSITION does past one turn — wraps at 4096, reports sign-magnitude
 * below zero, accumulates to 8085 in flight and shows 4 when it stops. Two of
 * those cannot both be true, and every guess so far has cost a build. So this
 * prints the sequence itself: raw hex, the signed reading, and the delta from
 * the sample before, at 20ms across the whole move.
 *
 * Read the deltas, not the values. A clean wrap shows one delta of about
 * ±4096; an accumulator shows none; a renormalisation at the end shows a single
 * large jump after the motion has stopped.
 */
static void doStepDump(long steps, uint32_t ms) {
    if (!requireStepMode("stepdump")) return;
    uint16_t raw = (uint16_t)labs(steps);
    if (raw > 32767) raw = 32767;
    if (steps > 0) raw |= 0x8000;          // direction, mapping unproven — see doStep

    Serial.printf("  %ld steps, sampling %lums at 20ms. ms, raw, signed, delta\n",
                  steps, (unsigned long)ms);

    uint16_t prev = 0;
    bool     havePrev = false;
    uint32_t started = millis();
    if (!bus.moveTo(target, raw, 1500)) { fail("step"); return; }

    while (millis() - started < ms) {
        delay(20);
        uint16_t now = 0;
        if (!bus.read16(target, ST_REG_PRESENT_POS, &now)) continue;

        int32_t delta = havePrev ? (int32_t)circlePos(now) - (int32_t)circlePos(prev) : 0;
        // Only print when something changed, or the log is mostly padding.
        if (!havePrev || now != prev) {
            Serial.printf("  %5lu  0x%04X  %+6ld  %+6ld\n",
                          (unsigned long)(millis() - started), now,
                          (long)circlePos(now), (long)delta);
        }
        prev = now; havePrev = true;
    }
    Serial.println(F("  ---- done. Settled value is the last row above."));
}

static void doDump(uint8_t addr, uint8_t len) {
    uint8_t buf[32];
    if (len > sizeof(buf)) len = sizeof(buf);
    if (!bus.readRegs(target, addr, len, buf)) { fail("dump"); return; }
    Serial.printf("  %u..%u:", addr, addr + len - 1);
    for (uint8_t i = 0; i < len; i++) Serial.printf(" %02X", buf[i]);
    Serial.println();
}

// -----------------------------------------------------------------------------
// STALL HOMING (2026-11-17): can the slider's hard stop BE the datum, with no switch?
//
// In step mode the servo forgets where it is at every power cycle, which is the whole job of the endstops. A rigid
// stop at the end of the rail could do it instead: drive into it at a LOWERED TORQUE LIMIT and call "the step count
// stopped falling with steps still to go" the datum. That is the slider driver's own stall test (kStallPolls in
// ST3215LinearDriver.cpp), a distance test, not a load threshold — load moves with speed and supply.
//
// What this measures, and nothing decides on it yet:
//   - repeatability: seat against the stop, then n times back off a fixed distance and drive back in. Each approach
//     should travel the back-off exactly; the spread across approaches is how repeatable the datum is.
//   - whether the capped torque still latches the servo's overload (the blinking LED of 2026-08-28), via the status byte.
//   - whether the torque limit register (48) takes, and whether the torque cycle — the only cancel step mode has —
//     puts it back to full. It is re-read after every cancel and re-written if it moved.
//   - the switches' state at each stall, if they are wired, to compare the stall point with where they trip.
// A key press aborts. The original torque limit is restored at the end, however it ends.
// -----------------------------------------------------------------------------
static const uint8_t kStallHomePolls = 5;       // as the driver: 5 polls of 20 ms with no progress
static const long    kStallHomeArrived = 8;     // a step command settles 3-4 short; this little left is arrival

static bool keyPressed() {
    if (!Serial.available()) return false;
    while (Serial.available()) Serial.read();
    return true;
}

// Step mode's only cancel (see stop() in ST3215LinearDriver.cpp): a new step command does not supersede one in flight.
static void cancelSteps() {
    bus.write8(target, ST_REG_TORQUE_ENABLE, 0);
    delay(20);
    bus.write8(target, ST_REG_TORQUE_ENABLE, 1);
}

struct Approach {
    enum End { ARRIVED, STALLED, TIMEOUT, ABORTED, LOST } end = LOST;
    long    carry = 0;        // register 56 before the command: a leftover from the last one would skew `travelled`
    long    travelled = 0;    // counts the servo reports it turned
    int16_t peakLoad = 0, endLoad = 0;
};
static const char* endName(Approach::End e) {
    return e == Approach::ARRIVED ? "ran out" : e == Approach::STALLED ? "STALLED" : e == Approach::TIMEOUT ? "timeout"
         : e == Approach::ABORTED ? "aborted" : "bus lost";
}

// `steps` signed: positive sets bit 15 (doStep's convention). Watches register 56 until it stops falling.
static Approach runSteps(long steps, uint16_t speed) {
    Approach a;
    const long want = min(labs(steps), 32767L);
    uint16_t raw = (uint16_t)want;
    if (steps > 0) raw |= 0x8000;
    uint16_t before = 0;
    if (bus.read16(target, ST_REG_PRESENT_POS, &before)) a.carry = before & 0x7FFF;
    if (!bus.moveTo(target, raw, speed)) return a;

    // A fault backstop only (completion is distance): three times the distance over the speed, plus 3 s.
    const uint32_t limitMs = 3000UL * (uint32_t)want / speed + 3000;
    const uint32_t t0 = millis();
    long last = -1;
    uint8_t still = 0, misses = 0, polls = 0;
    bool progress = false;
    while (true) {
        if (keyPressed()) { a.end = Approach::ABORTED; break; }
        if (millis() - t0 > limitMs) { a.end = Approach::TIMEOUT; break; }
        delay(20);
        uint16_t r = 0, ld = 0;
        if (!bus.read16(target, ST_REG_PRESENT_POS, &r)) { if (++misses >= 5) { a.end = Approach::LOST; break; } continue; }
        misses = 0;
        if (polls < 255) polls++;
        const long rem = r & 0x7FFF;
        if (bus.read16(target, ST_REG_PRESENT_LOAD, &ld)) {
            a.endLoad = signedLoad(ld);
            if (abs(a.endLoad) > abs(a.peakLoad)) a.peakLoad = a.endLoad;
        }
        if (last >= 0 && rem < last) { progress = true; still = 0; } else if (last >= 0) still++;
        last = rem;
        // Already against the stop never shows progress, so after half a second stillness alone counts.
        if (rem <= 3 || (still >= kStallHomePolls && (progress || polls >= 25))) {
            a.end = rem <= kStallHomeArrived ? Approach::ARRIVED : Approach::STALLED;
            break;
        }
    }
    a.travelled = last < 0 ? 0 : want - last;
    if (a.end != Approach::ARRIVED) cancelSteps();
    return a;
}

static void printSwitches() {
#ifdef PIN_ENDSTOP_HOME
    // NC to GND with a pull-up: HIGH is triggered, and also no switch wired at all.
    Serial.printf("  switches: D8 %s, D9 %s\n", digitalRead(PIN_ENDSTOP_HOME) ? "HIGH" : "low",
                  digitalRead(PIN_ENDSTOP_MAX) ? "HIGH" : "low");
#endif
}

// Re-read the limit after a cancel; if the torque cycle reset it, say so and put it back.
static void holdTorqueLimit(uint16_t limit) {
    uint16_t now = 0;
    if (!bus.read16(target, ST_REG_TORQUE_LIMIT, &now)) { Serial.println(F("  (couldn't re-read the torque limit)")); return; }
    if (now == limit) return;
    Serial.printf("  the torque cycle put the limit to %u — writing %u again\n", now, limit);
    bus.write16(target, ST_REG_TORQUE_LIMIT, limit);
}

static void printStatus() {
    uint8_t err = 0;
    if (bus.ping(target, &err) && (err & 0x20)) Serial.println(F("  ⚠ OVERLOAD latched in the status byte"));
}

static void doStallHome(int dir, int pct, uint16_t speed, int n, float backoffMm) {
    if (dir != 1 && dir != -1)  { Serial.println(F("  stallhome <+1|-1> [limit% 25] [speed] [n 10] [backoff mm 20]")); return; }
    if (pct < 5 || pct > 100)   { Serial.println(F("  limit is 5..100 percent")); return; }
    if (speed == 0)             { Serial.println(F("  speed 0 is FULL speed on this part, not stop — give a number")); return; }
    if (!requireStepMode("stallhome")) return;
    uint8_t torque = 0;
    if (!bus.read8(target, ST_REG_TORQUE_ENABLE, &torque) || !torque) { Serial.println(F("  torque is OFF: `torque on` first")); return; }

    uint16_t original = 0;
    if (!bus.read16(target, ST_REG_TORQUE_LIMIT, &original)) { fail("read torque limit"); return; }
    const uint16_t limit = (uint16_t)(pct * 10);
    uint16_t took = 0;
    if (!bus.write16(target, ST_REG_TORQUE_LIMIT, limit) || !bus.read16(target, ST_REG_TORQUE_LIMIT, &took) || took != limit) {
        Serial.printf("  torque limit did not take (wrote %u, reads %u) — not driving into anything\n", limit, took);
        bus.write16(target, ST_REG_TORQUE_LIMIT, original);
        return;
    }
    const long backoff = lroundf(backoffMm * ST3215_COUNTS_PER_MM);
    // Each approach is asked for the back-off plus 10 mm: a stop that is not there within that is a finding, not a
    // reason to keep driving.
    const long reach = backoff + lroundf(10 * ST3215_COUNTS_PER_MM);
    Serial.printf("  limit %u (was %u), speed %u, back-off %ld counts (%.1f mm). Any key aborts.\n",
                  limit, original, speed, backoff, backoffMm);

    // Seat: up to the longest rail the driver allows. Nothing is counted from this one.
    Serial.println(F("  seating against the stop..."));
    Approach a = runSteps(dir * lroundf(HOMING_MAX_TRAVEL_MM * ST3215_COUNTS_PER_MM), speed);
    Serial.printf("  seat: %s after %ld counts, peak load %d, at the stop %d\n", endName(a.end), a.travelled, a.peakLoad, a.endLoad);
    printSwitches();
    printStatus();
    holdTorqueLimit(limit);

    long lo = LONG_MAX, hi = LONG_MIN, sum = 0;
    int got = 0;
    if (a.end == Approach::STALLED) {
        Serial.println(F("   #  back-off       approach  carry  peak  at-stop"));
        for (int i = 1; i <= n; i++) {
            Approach b = runSteps(-dir * backoff, speed);
            if (b.end != Approach::ARRIVED) {
                Serial.printf("  back-off %d %s after %ld counts — stopping\n", i, endName(b.end), b.travelled);
                break;
            }
            Approach c = runSteps(dir * reach, speed);
            Serial.printf("  %2d  %5ld %-7s  %5ld %-7s  %5ld  %4d  %4d\n", i, b.travelled, endName(b.end),
                          c.travelled, endName(c.end), c.carry, c.peakLoad, c.endLoad);
            if (c.end != Approach::STALLED) { Serial.println(F("  no stop where the last one was — stopping")); break; }
            printStatus();
            holdTorqueLimit(limit);
            lo = min(lo, c.travelled); hi = max(hi, c.travelled); sum += c.travelled; got++;
        }
        printSwitches();
    } else {
        Serial.println(F("  no stall to seat against — nothing to repeat"));
    }

    bus.write16(target, ST_REG_TORQUE_LIMIT, original);
    uint16_t back = 0;
    bus.read16(target, ST_REG_TORQUE_LIMIT, &back);
    Serial.printf("  torque limit restored to %u%s\n", back, back == original ? "" : " — NOT what it was");
    if (got) {
        Serial.printf("  %d approaches: mean %.1f counts (%.2f mm), spread %ld counts = %.2f mm\n", got,
                      (float)sum / got, (float)sum / got / ST3215_COUNTS_PER_MM, hi - lo, (hi - lo) / ST3215_COUNTS_PER_MM);
        Serial.println(F("  each approach should equal its back-off; the spread is the datum's repeatability"));
    }
}

// -----------------------------------------------------------------------------
// HOW HARD IS THE GATE, AND HOW FAR CAN THE WIRE GO (2026-10-29)
//
// Two questions the bus-servo chain design waits on (docs/mockups/bus-chain.html):
//   cycle    swing between two positions and report the PEAK load, current and voltage sag of each move. On a printed
//            gate this says how much servo it actually needs: a peak well under a third of this servo's torque means a
//            smaller (lower-current) bus servo will do, and less current is what lets the wire run longer.
//   linktest count failed reads at the present baud — on a long cable, and optionally WHILE the servo works, because the
//            motor's current shares the data's ground wire and a stall is when a reply garbles.
// Both refuse to move a servo whose torque is off or that is not in position mode: a bench sequence sets the state it
// depends on (firmware/CLAUDE.md), and a leftover mode would read as a gate that "needs no torque".
// -----------------------------------------------------------------------------
static bool readyToMove() {
    uint8_t mode = 255, torque = 0;
    if (!bus.read8(target, ST_REG_MODE, &mode) || !bus.read8(target, ST_REG_TORQUE_ENABLE, &torque)) { fail("read mode/torque"); return false; }
    if (mode != 0) { Serial.printf("  mode is %u: `mode 0` (position) first\n", mode); return false; }
    if (!torque)   { Serial.println(F("  torque is OFF: `torque on` first")); return false; }
    return true;
}

struct MoveStats { uint32_t ms = 0; int16_t peakLoad = 0; uint16_t peakCur = 0; uint8_t minVolt = 255; int16_t err = 0; bool arrived = false; uint32_t reads = 0, misses = 0; };

// Command one move and sample it every ~5 ms until it stops (or 6 s).
static MoveStats sampleMove(uint16_t goal, uint16_t speed) {
    MoveStats st;
    uint16_t from = 0;
    bus.read16(target, ST_REG_PRESENT_POS, &from);
    if (!bus.moveTo(target, goal, speed)) { fail("move"); return st; }
    const uint32_t t0 = millis();
    uint32_t stillSince = 0;
    // Long enough for the move asked for: a slow speed is steps per second, and a fixed 6 s cut `speed 30` off a third
    // of the way into every swing (bench 2026-11-01). Twice the distance over the speed, plus 3 s; 6 s at full speed.
    const uint32_t dist = (uint32_t)abs((int)goal - (int)from);
    const uint32_t limitMs = speed ? (2000UL * dist / speed + 3000) : 6000;
    uint16_t lastPos = from;
    while (millis() - t0 < limitMs) {
        uint16_t load = 0, cur = 0, pos = 0; uint8_t volt = 0, moving = 1;
        const bool ok = bus.read16(target, ST_REG_PRESENT_LOAD, &load) && bus.read16(target, ST_REG_PRESENT_POS, &pos) &&
                        bus.read8(target, ST_REG_MOVING, &moving);
        bus.read16(target, ST_REG_PRESENT_CURRENT, &cur);
        bus.read8(target, ST_REG_PRESENT_VOLTAGE, &volt);
        st.reads++;
        if (!ok) { st.misses++; delay(5); continue; }
        lastPos = pos;
        const int16_t l = signedLoad(load);
        if (abs(l) > abs(st.peakLoad)) st.peakLoad = l;
        if (cur > st.peakCur) st.peakCur = cur;
        if (volt && volt < st.minVolt) st.minVolt = volt;
        // Stopped is not arrived: a servo too weak to turn (a 5 V supply, 2026-11-01) stops at once, at 100 % load, where it was.
        if (!moving) { if (!stillSince) stillSince = millis(); if (millis() - stillSince > 60) { st.err = (int16_t)pos - (int16_t)goal; st.arrived = abs(st.err) <= 30; break; } }
        else stillSince = 0;
        delay(5);
    }
    st.ms = millis() - t0;
    if (!st.arrived && !stillSince) st.err = (int16_t)lastPos - (int16_t)goal;   // timed out still moving: where it got to
    return st;
}

static void doCycle(uint16_t a, uint16_t b, int n, uint16_t speed) {
    if (!readyToMove()) return;
    Serial.printf("  cycling id %u between %u and %u, %d times, speed %u (0 = the servo's max)\n", target, a, b, n, speed);
    int16_t worst = 0; uint16_t worstCur = 0; uint8_t lowV = 255; uint32_t misses = 0, reads = 0;
    for (int i = 0; i < n * 2; i++) {
        const uint16_t goal = (i % 2) ? b : a;
        const MoveStats st = sampleMove(goal, speed);
        Serial.printf("  -> %4u  %s in %4lums  peak load %+5.1f%%  peak current %4u  min %4.1fV  error %+d counts\n",
                      goal, st.arrived ? "arrived" : "STOPPED SHORT", (unsigned long)st.ms, st.peakLoad / 10.0f, st.peakCur,
                      st.minVolt == 255 ? 0.0f : st.minVolt / 10.0f, st.err);
        if (abs(st.peakLoad) > abs(worst)) worst = st.peakLoad;
        if (st.peakCur > worstCur) worstCur = st.peakCur;
        if (st.minVolt < lowV) lowV = st.minVolt;
        reads += st.reads; misses += st.misses;
        delay(300);
    }
    Serial.printf("  WORST: peak load %.1f%% of this servo's torque, peak current %u (register units), lowest %.1fV, %lu of %lu reads missed\n",
                  abs(worst) / 10.0f, worstCur, lowV == 255 ? 0.0f : lowV / 10.0f, (unsigned long)misses, (unsigned long)reads);
    if (lowV != 255 && lowV < 60)
        Serial.printf("  ⚠ the supply fell to %.1fV — an ST3215 needs 6-12.6V, so these loads say nothing about the gate yet\n", lowV / 10.0f);
    else Serial.println(F("  A gate peaking well under ~30% could run on a servo with a third of this torque (and current)."));
}

static void doLinkTest(uint32_t n, bool working) {
    if (working && !readyToMove()) return;
    uint16_t here = 0;
    if (working && !bus.read16(target, ST_REG_PRESENT_POS, &here)) { fail("read position"); return; }
    const uint16_t a = here > 400 ? here - 300 : here + 300, b = here;
    Serial.printf("  %lu reads of id %u at %lu baud%s\n", (unsigned long)n, target, (unsigned long)busBaud,
                  working ? ", the servo swinging 300 counts back and forth meanwhile" : "");
    uint32_t miss = 0, worstRun = 0, run = 0, lastSwing = 0; bool toA = true;
    const uint32_t t0 = millis();
    for (uint32_t i = 0; i < n; i++) {
        if (working && millis() - lastSwing > 900) { bus.moveTo(target, toA ? a : b, 0); toA = !toA; lastSwing = millis(); }
        uint16_t pos = 0;
        if (bus.read16(target, ST_REG_PRESENT_POS, &pos)) run = 0;
        else { miss++; run++; if (run > worstRun) worstRun = run; }
        if ((i & 63) == 0) yield();
    }
    const uint32_t ms = millis() - t0;
    if (working) bus.moveTo(target, b, 0);
    Serial.printf("  %lu of %lu failed (%.2f%%), longest run of failures %lu, %.2f ms a read\n",
                  (unsigned long)miss, (unsigned long)n, n ? 100.0f * miss / n : 0.0f, (unsigned long)worstRun, n ? (float)ms / n : 0.0f);
    Serial.println(F("  Record it with the cable length and gauge. Try `baud 250000` / `baud 115200` and run it again."));
}

// Renumber the servo we are talking to, and change ITS baud — both written to the servo's EEPROM, so they survive a
// power cycle. Feetech's baud register holds an index, not a rate (ST_REG_BAUD). Each checks the servo answers at the
// new setting before saying it worked: a servo set to a rate nobody listens at is a servo that seems to have vanished.
static const uint32_t kServoBauds[] = {1000000, 500000, 250000, 128000, 115200, 76800, 57600, 38400};
static void doSetId(long v) {
    if (v < 1 || v > 253) { Serial.println(F("  setid 1..253")); return; }
    uint8_t err = 0;
    if (bus.ping((uint8_t)v, &err)) { Serial.printf("  id %ld already answers: two servos with one number garble each other\n", v); return; }
    // By hand, not writeEeprom8(): that re-locks and reads back at the OLD id, which stops answering the moment the
    // write lands, so it reports a failure for a renumber that worked. Unlock at the old id, write, lock at the new one.
    if (!bus.eepromUnlocked(target, true)) { fail("unlock the EEPROM"); return; }
    delay(5);
    if (!bus.write8(target, ST_REG_ID, (uint8_t)v)) { bus.eepromUnlocked(target, false); fail("write the id"); return; }
    delay(30);
    bus.write8((uint8_t)v, ST_REG_LOCK, 1);
    delay(5);
    if (!bus.ping((uint8_t)v, &err)) { Serial.printf("  wrote it, but nothing answers as %ld — `scan` to see where it went\n", v); return; }
    Serial.printf("  id %u is now id %ld (saved in the servo); talking to %ld\n", target, v, v);
    target = (uint8_t)v;
}
static void doServoBaud(long rate) {
    int idx = -1;
    for (int i = 0; i < 8; i++) if ((long)kServoBauds[i] == rate) idx = i;
    if (idx < 0) { Serial.println(F("  servobaud 1000000|500000|250000|128000|115200|76800|57600|38400")); return; }
    if (!bus.writeEeprom8(target, ST_REG_BAUD, (uint8_t)idx)) { fail("write the baud"); return; }
    delay(30);
    busBaud = (uint32_t)rate;
    bus.begin(busBaud);
    uint8_t err = 0;
    // writeEeprom8 re-locked at the OLD baud, which the servo may already have left: lock it again at the new one.
    bus.write8(target, ST_REG_LOCK, 1);
    if (bus.ping(target, &err)) Serial.printf("  id %u now talks at %ld (saved in the servo), and so does the bus\n", target, rate);
    else Serial.printf("  wrote %ld, but id %u does not answer at it — `sweep` finds it\n", rate, target);
}

// HOME, for a gate that turns less than a revolution (a ball valve, a manifold). There is no potentiometer: a 12-bit
// magnetic encoder gives the absolute position within one turn, so at power-up the servo already knows where it is and
// nothing needs a homing sweep (only the slider's multi-turn mode loses count, which is why it has endstops). What the
// servo keeps is its CENTRE, position 2048: `home` goes there, and `sethome` makes wherever the shaft is now the new
// centre — Feetech's "write 128 to the torque register", which stores an offset in the servo's EEPROM. That command is
// from Feetech's documentation and confirmed on our ST3215, power cycle included (2026-12-23). Send it with torque OFF: a
// held servo still has its old goal, which is somewhere else once the centre moves.
static void doHome() {
    if (!readyToMove()) return;
    if (!bus.moveTo(target, 2048, 0)) { fail("move"); return; }
    Serial.println(F("  going to the servo's centre (2048) — `read` when it stops"));
}
static void doSetHome() {
    uint16_t before = 0, after = 0;
    if (!bus.read16(target, ST_REG_PRESENT_POS, &before)) { fail("read position"); return; }
    // NOT writeEeprom8: it reads the register back to verify, and 128 is a command the servo acts on, not a value that
    // stays — so the check failed every time, even on a servo where it may have worked (bench 2026-11-01). Unlock, send,
    // re-lock, and judge by the position instead.
    bus.write8(target, ST_REG_LOCK, 0);
    delay(5);
    const bool sent = bus.write8(target, ST_REG_TORQUE_ENABLE, 128);
    delay(20);
    bus.write8(target, ST_REG_LOCK, 1);
    if (!sent) { fail("send the set-centre command"); return; }
    delay(50);
    if (!bus.read16(target, ST_REG_PRESENT_POS, &after)) { fail("read position back"); return; }
    Serial.printf("  was %u, now reads %u — %s\n", before, after,
                  (after > 2038 && after < 2058) ? "this spot is the servo's centre now (saved in it)"
                                                 : "NOT 2048: the command did not take on this servo; nothing else changed");
}

static void doMove(uint16_t pos, long speed) {
    if (pos > ST_POS_MAX) pos = ST_POS_MAX;
    // Speed rides with the position in one write, or it is ignored entirely.
    if (!bus.moveTo(target, pos, speed >= 0 ? (uint16_t)speed : 0)) { fail("move"); return; }
    Serial.printf("  goal %u at speed %ld sent\n", pos, speed >= 0 ? speed : 0);
}

/**
 * Stop where it is, still holding.
 *
 * There is no stop instruction on this protocol — a move is a goal, not a
 * command you can cancel — so stopping means making the goal the present
 * position. It still holds afterwards: `torque off` is the other kind of stop,
 * and on a gate they mean very different things.
 */
static void doStop() {
    uint16_t pos = 0;
    if (!bus.read16(target, ST_REG_PRESENT_POS, &pos)) { fail("read position"); return; }
    // Aim at where it is, at the speed it can decelerate with. It will overshoot
    // and come back — a full-speed run overshot ~1000 counts on the bench — so
    // "stopped" means "settled near here", not "froze on the spot".
    if (!bus.moveTo(target, pos, 0)) { fail("stop"); return; }
    Serial.printf("  aiming at %u — it overshoots and returns; `read` to see where it settled\n", pos);
}

static void doTorque(bool on) {
    if (!bus.write8(target, ST_REG_TORQUE_ENABLE, on ? 1 : 0)) { fail("torque"); return; }
    Serial.printf("  torque %s\n", on ? "ON — it will hold, and it will move when told"
                                      : "off — the shaft is free");
}

static void doMode(uint8_t mode) {
    // Mode lives in EEPROM behind the register-55 lock, so this goes through the
    // unlock/write/verify path. A plain write reads back correct and evaporates
    // on the next power cycle — see ST3215Bus::eepromUnlocked.
    if (!bus.writeEeprom8(target, ST_REG_MODE, mode)) { fail("mode"); return; }
    Serial.printf("  mode %u written and verified — this one survives a power cycle\n", mode);
}

// -----------------------------------------------------------------------------
// The suite
//
// One command that exercises everything this bench has established, prints a
// PASS/FAIL line per check and a compact baseline at the end. It exists so a
// build's behaviour is a REPORT rather than a transcript of hand-typed commands
// interpreted twice — half the wrong conclusions in this file's history came
// from a command landing in a state left by the one before it.
//
// Rules for anything added here:
//   - set the state you depend on, never inherit it;
//   - put the servo back the way you found it before returning;
//   - a check that cannot fail is not a check, it is a measurement — label it
//     MEAS and leave it out of the pass count.
// -----------------------------------------------------------------------------

static uint8_t sPass, sFail, sStep;

static void check(const char* name, bool ok, const char* fmt, ...) {
    char detail[120];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(detail, sizeof(detail), fmt, ap);
    va_end(ap);
    ok ? sPass++ : sFail++;
    Serial.printf("  [%2u] %-22s %s  %s\n", ++sStep, name, ok ? "PASS" : "FAIL", detail);
}

static void meas(const char* name, const char* fmt, ...) {
    char detail[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(detail, sizeof(detail), fmt, ap);
    va_end(ap);
    Serial.printf("  [%2u] %-22s MEAS  %s\n", ++sStep, name, detail);
}

void doSuite() {
    sPass = sFail = sStep = 0;
    Serial.println(F("\n  ST3215 suite — THE SHAFT WILL TURN. Nothing should be bolted to it.\n"));

    // ---- it is there, and we know what state it is in -----------------------
    uint8_t err = 0;
    if (!bus.ping(target, &err)) {
        Serial.printf("  no servo at id %u — `sweep` first. Suite aborted.\n", target);
        return;
    }
    check("ping", err == 0, "id %u, status 0x%02X", target, err);

    // Through the lock, or these are RAM-only and the next power cycle undoes
    // them without saying so.
    bus.writeEeprom8(target, ST_REG_MODE, 0);
    bus.writeEeprom16(target, ST_REG_MIN_ANGLE, 0);
    bus.writeEeprom16(target, ST_REG_MAX_ANGLE, ST_POS_MAX);
    bus.write8(target, ST_REG_TORQUE_ENABLE, 1);          // RAM, no lock involved

    uint8_t mode = 255, torque = 255;
    uint16_t lo = 1, hi = 0;
    // A failed READ is not a failed STATE, and conflating them cost a run: a
    // transient miss right after a servo power cycle printed "torque 255" and
    // read as a fault in the servo rather than a dropped reply.
    bool got = bus.read8(target, ST_REG_MODE, &mode)
             & bus.read8(target, ST_REG_TORQUE_ENABLE, &torque)
             & bus.read16(target, ST_REG_MIN_ANGLE, &lo)
             & bus.read16(target, ST_REG_MAX_ANGLE, &hi);
    if (!got) {
        check("state readback", false, "a register read failed: %s — bus, not state", bus.lastError());
    } else {
        check("state readback", mode == 0 && torque == 1 && lo == 0 && hi == ST_POS_MAX,
              "mode %u torque %u limits %u..%u", mode, torque, lo, hi);
    }

    uint8_t volt = 0, temp = 0;
    bus.read8(target, ST_REG_PRESENT_VOLTAGE, &volt);
    bus.read8(target, ST_REG_PRESENT_TEMP, &temp);
    // Wide bounds on purpose: this rig has run at 9V and at 12V, and the check
    // is "plausible supply", not "the supply I expected".
    check("supply + temp", volt >= 60 && volt <= 145 && temp < 60,
          "%.1fV, %u C", volt / 10.0f, temp);

    // ---- it goes where it is told -------------------------------------------
    // Park first: "travel to 3000" from 2997 passed in 0.00s once, which proved
    // nothing at all.
    settleAt(500, 0);
    Settle a = settleAt(3000, 0);
    check("travel to 3000", a.arrived && a.from != a.pos, "%u -> %u in %.2fs", a.from, a.pos, a.ms / 1000.0f);
    Settle b = settleAt(500, 0);
    check("travel to 500", b.arrived && b.from != b.pos, "%u -> %u in %.2fs", b.from, b.pos, b.ms / 1000.0f);

    meas("top speed", "%.0f counts/s = %.1f rpm at speed 0",
         measuredCps(b), measuredCps(b) * 60.0f / 4096.0f);

    // ---- speed means counts per second --------------------------------------
    // Loose tolerance by design: a settle includes both acceleration ramps, so a
    // measured figure is always under the setting. The question is whether the
    // number tracks, not whether it matches.
    //
    // These failed flat (asked 300, got 1599) until the move became a single
    // block write of position+time+speed. A standalone GOAL_SPEED write is
    // accepted, reads back, and does nothing.
    struct { uint16_t goal; long speed; } legs[] = { { 3000, 300 }, { 500, 1200 } };
    for (auto& leg : legs) {
        Settle s = settleAt(leg.goal, leg.speed);
        float cps = measuredCps(s);
        float ratio = leg.speed ? cps / leg.speed : 0;
        check("speed tracks", s.arrived && ratio > 0.6f && ratio < 1.15f,
              "asked %ld, measured %.0f counts/s (%.0f%%)", leg.speed, cps, ratio * 100);
    }

    // Does the servo even keep what we wrote? Worth its own line, because
    // "written, readable, and ignored" is a state we have now seen.
    uint16_t spdBack = 0;
    bus.read16(target, ST_REG_GOAL_SPEED, &spdBack);
    meas("goal speed readback", "register 46 holds %u after the last move", spdBack);

    // ---- a goal written mid-move is honoured --------------------------------
    // This is what `stop` is built on, and what a make-before-break gate change
    // will lean on: the servo must abandon a move in flight when re-aimed.
    bus.write16(target, ST_REG_GOAL_SPEED, 400);
    bus.write16(target, ST_REG_GOAL_POSITION, 3500);
    delay(600);                                   // let it get properly under way
    Settle r = settleAt(1000, 400);
    check("retarget mid-move", r.arrived, "diverted to %u", r.pos);

    // ---- stop, and hold ------------------------------------------------------
    // A stop is not a freeze. Caught at full speed the shaft overshot ~1000
    // counts and then came back, and sampling 500ms in caught it mid-return and
    // called it a failure. So: let it settle, then ask the two questions that
    // actually matter — did it end up near where it was told, and did it STAY.
    settleAt(500, 0);
    bus.moveTo(target, 3500, 400);
    delay(900);
    uint16_t caught = 0;
    bus.read16(target, ST_REG_PRESENT_POS, &caught);
    bus.moveTo(target, caught, 0);                      // this is what `stop` does

    uint16_t peak = caught, settled = caught;
    uint32_t until = millis() + 2500;
    while ((int32_t)(millis() - until) < 0) {
        delay(20);
        bus.read16(target, ST_REG_PRESENT_POS, &settled);
        if (settled > peak) peak = settled;
    }
    uint16_t later = 0;
    delay(600);
    bus.read16(target, ST_REG_PRESENT_POS, &later);

    meas("stopping distance", "overshot %ld counts past the catch at speed 400",
         (long)peak - (long)caught);
    check("stop and hold", labs((long)later - (long)settled) <= kCloseEnough
                           && labs((long)settled - (long)caught) < 200,
          "caught %u, settled %+ld, then moved %+ld",
          caught, (long)settled - (long)caught, (long)later - (long)settled);

    // ---- does it land in the same place twice? -------------------------------
    uint16_t lowest = 0xFFFF, highest = 0;
    for (uint8_t i = 0; i < 3; i++) {
        settleAt(1000, 0);
        Settle s = settleAt(3000, 800);
        if (s.pos < lowest)  lowest = s.pos;
        if (s.pos > highest) highest = s.pos;
    }
    check("repeatability", (highest - lowest) <= 12, "3 approaches spread %u counts (%u..%u)",
          highest - lowest, lowest, highest);

    // ---- the EEPROM lock -----------------------------------------------------
    // Register 55 guards every setting below address 40. Written past it, a
    // value reads back correctly and vanishes on the next restart, which is how
    // "mode 3, confirmed" survived a dozen readbacks and no power cycles.
    uint8_t lockState = 255;
    bus.read8(target, ST_REG_LOCK, &lockState);
    check("eeprom re-locked", lockState == 1, "register 55 reads %u after the writes above", lockState);

    // ---- stepping: travel past one turn --------------------------------------
    //
    // The slider's actual mode. What is true, all of it measured:
    //   - mode 3 is STEPPING. Register 42 there is a NUMBER OF STEPS, not a
    //     position, with bit 15 as direction.
    //   - it needs both angle limits at 0, and the mode written through the
    //     EEPROM lock, or the setting evaporates at the next power cycle.
    //
    // What is NOT known, and was twice believed on mode-0 evidence: which way
    // bit 15 counts, and what PRESENT_POSITION does past one turn. Every trace
    // we had was taken after the suite restored mode 0, where a step count is
    // read as a masked position — see the comment above circlePos().
    //
    // A mode change now takes effect immediately (the EEPROM lock was the whole
    // mechanism; no power cycle is involved), but this suite has just set mode 0
    // above, so a single run still only reports what it finds. `stepmode on`
    // then `suite` is the sequence that exercises the stepping path.
    uint8_t stepMode = 255;
    bus.read8(target, ST_REG_MODE, &stepMode);
    if (stepMode != 3) {
        meas("stepping", "mode %u — this suite runs the position checks; for stepping: `stepmode on`, then `suite` again",
             stepMode);
    } else {
        bus.write8(target, ST_REG_TORQUE_ENABLE, 1);      // a freshly powered servo holds nothing
        delay(50);

        // Register 56 in step mode is a COUNTDOWN of steps still to go, not a
        // position — so this measures the countdown, not a displacement. Two
        // 4096-step commands in the same direction: the second must restart the
        // count rather than continue the first, which is what tells a remaining
        // counter apart from an accumulator.
        const uint16_t kSteps = 4096;
        long first = 0, settledA = 0, second = 0, settledB = 0;
        uint32_t travelMs = 0;

        uint16_t before = 0;
        bus.read16(target, ST_REG_PRESENT_POS, &before);
        long residual = (long)(before & 0x7FFF);

        for (int pass = 0; pass < 2; pass++) {
            uint32_t t0 = millis();
            bus.moveTo(target, kSteps | 0x8000, 1500);
            delay(20);
            uint16_t r = 0;
            bus.read16(target, ST_REG_PRESENT_POS, &r);
            long start = (long)(r & 0x7FFF);

            // Done when the count stops falling, NOT when it reaches zero: it
            // settles a few counts short every time (3 and 4 on 2026-08-28).
            long last = start; int still = 0;
            while (millis() - t0 < 8000 && still < 10) {
                delay(20);
                if (!bus.read16(target, ST_REG_PRESENT_POS, &r)) continue;
                long now = (long)(r & 0x7FFF);
                still = (now == last) ? still + 1 : 0;
                last = now;
            }
            if (pass == 0) { first = start;  settledA = last; travelMs = millis() - t0; }
            else           { second = start; settledB = last; }
        }

        meas("step countdown", "%ld left before, then %ld -> %ld, then %ld -> %ld",
             residual, first, settledA, second, settledB);
        check("countdown restarts", second > kSteps - 200 && second < kSteps + 200,
              "second command read %ld, not a continuation of %ld", second, settledA);
        check("carries the remainder", first >= kSteps && first <= kSteps + 50,
              "asked %u with %ld outstanding, register showed %ld", kSteps, residual, first);
        check("retires the count", settledA < 20 && settledB < 20,
              "settled at %ld and %ld — short of zero, but done", settledA, settledB);
        meas("step rate", "%lu ms for %u steps = %ld counts/s including the ramp",
             (unsigned long)travelMs, kSteps, travelMs ? (long)kSteps * 1000 / (long)travelMs : 0);
        // Two turns in this section; three are proven. The vendor claims ~7.
        meas("turn budget", "3 turns confirmed in one command (2026-08-28); the ceiling is untested");
    }

    // ---- put it back ---------------------------------------------------------
    // A servo left in stepping mode was PUT there deliberately — restoring it to
    // position mode behind the operator's back would undo the setup they just
    // power-cycled to apply, which is the sort of help nobody asked for.
    if (stepMode == 3) {
        bus.read8(target, ST_REG_MODE, &mode);
        check("left as found", mode == 3, "still in stepping mode, limits untouched");
    } else {
        bus.writeEeprom8(target, ST_REG_MODE, 0);
        bus.writeEeprom16(target, ST_REG_MIN_ANGLE, 0);
        bus.writeEeprom16(target, ST_REG_MAX_ANGLE, ST_POS_MAX);
        delay(50);
        settleAt(2048, 800);
        bus.read8(target, ST_REG_MODE, &mode);
        bus.read16(target, ST_REG_MAX_ANGLE, &hi);
        check("restored", mode == 0 && hi == ST_POS_MAX, "mode %u, limits 0..%u, parked at centre", mode, hi);
    }

    Serial.printf("\n  %u passed, %u failed, %u checks total.\n", sPass, sFail, sStep);
    Serial.println(F("  Paste this block back; it is the baseline for the next build.\n"));
}

// -----------------------------------------------------------------------------
// The console
// -----------------------------------------------------------------------------

/** Word `n` of the line, or "" — a tiny split so the parser below reads flat. */
static String arg(const String& line, int n) {
    int start = 0;
    for (int word = 0; ; word++) {
        while (start < (int)line.length() && line[start] == ' ') start++;
        int end = line.indexOf(' ', start);
        if (end < 0) end = line.length();
        if (word == n) return line.substring(start, end);
        if (end >= (int)line.length()) return String();
        start = end + 1;
    }
}

static void handle(const String& line) {
    String cmd = arg(line, 0);
    if (!cmd.length()) return;

    if (cmd == "help" || cmd == "?")      { help(); return; }
    if (cmd == "scan")                    { doScan(arg(line,1).length() ? arg(line,1).toInt() : 20); return; }
    if (cmd == "sweep")                   { doSweep(arg(line,1).length() ? arg(line,1).toInt() : 20); return; }
    if (cmd == "selftest") { doSelfTest(arg(line,1) != "wire"); return; }
    if (cmd == "continuity") { doContinuity(); return; }
    if (cmd == "blast")    { doBlast(arg(line,1).length() ? (uint32_t)arg(line,1).toInt() : 5); return; }
    if (cmd == "pins") {
        Serial.printf("  TX GPIO%d, RX GPIO%d (%s)\n", bus.txPin(), bus.rxPin(),
                      bus.swapped() ? "swapped" : "as the board header has them");
        return;
    }
    if (cmd == "swap") {
        bus.begin(busBaud, !bus.swapped());
        Serial.printf("  reopened: TX GPIO%d, RX GPIO%d\n", bus.txPin(), bus.rxPin());
        return;
    }

    if (cmd == "baud") {
        long b = arg(line, 1).toInt();
        if (b <= 0) { Serial.println(F("  baud <n>")); return; }
        busBaud = (uint32_t)b;
        bus.begin(busBaud);
        Serial.printf("  bus reopened at %lu\n", (unsigned long)busBaud);
        return;
    }
    if (cmd == "id") {
        long v = arg(line, 1).toInt();
        if (v < 0 || v > 253) { Serial.println(F("  id 0..253")); return; }
        target = (uint8_t)v;
        Serial.printf("  talking to id %u\n", target);
        return;
    }

    if (cmd == "setid")     { doSetId(arg(line,1).toInt()); return; }
    if (cmd == "home")      { doHome(); return; }
    if (cmd == "sethome")   { doSetHome(); return; }
    if (cmd == "servobaud") { doServoBaud(arg(line,1).toInt()); return; }
    if (cmd == "ping") {
        uint8_t err = 0;
        if (!bus.ping(target, &err)) { fail("ping"); return; }
        Serial.printf("  id %u is there\n", target);
        printErrBits(err);
        // Which of the two wirings this is, answered by the bus rather than by
        // looking at the bench. Both work; knowing which one you are on is what
        // makes the next odd symptom readable.
        Serial.printf("  wiring: %s\n", bus.echoSeen()
            ? "our own frames come back — TX and RX share the wire"
            : "no echo — something is turning the line around (buffered adapter)");
        return;
    }
    if (cmd == "read")   { doRead(); return; }
    if (cmd == "watch")  { watching = true; nextTick = 0; Serial.println(F("  watching — press any key")); return; }
    if (cmd == "dump")   { doDump((uint8_t)arg(line,1).toInt(), (uint8_t)max(1L, arg(line,2).toInt())); return; }

    if (cmd == "torque") { doTorque(arg(line,1) == "on"); return; }
    if (cmd == "move") {
        if (!arg(line,1).length()) { Serial.println(F("  move <0..4095> [speed]")); return; }
        doMove((uint16_t)arg(line,1).toInt(), arg(line,2).length() ? arg(line,2).toInt() : -1);
        return;
    }
    if (cmd == "stop")   { doStop(); return; }
    if (cmd == "centre" || cmd == "center") { doMove(2048, -1); return; }
    if (cmd == "mode")   { doMode((uint8_t)arg(line,1).toInt()); return; }
    if (cmd == "limits")   { doLimits(arg(line,1) != "turn"); return; }
    if (cmd == "stepmode") { doStepMode(arg(line,1) != "off"); return; }
    if (cmd == "stepdump") {
        if (!arg(line,1).length()) { Serial.println(F("  stepdump <steps> [ms]")); return; }
        doStepDump(arg(line,1).toInt(), arg(line,2).length() ? (uint32_t)arg(line,2).toInt() : 6000);
        return;
    }
    if (cmd == "zero") {
        uint16_t pos = 0;
        if (!bus.read16(target, ST_REG_PRESENT_POS, &pos)) { fail("zero"); return; }
        origin = circlePos(pos);
        Serial.printf("  origin set at %+ld — readings are shown relative to it\n", (long)origin);
        return;
    }
    if (cmd == "step") {
        if (!arg(line,1).length()) { Serial.println(F("  step <steps> — signed; 4096 is a turn's worth")); return; }
        doStep(arg(line,1).toInt());
        return;
    }
    if (cmd == "suite")  { doSuite(); return; }
    if (cmd == "stallhome") {
        doStallHome((int)arg(line,1).toInt(),
                    arg(line,2).length() ? (int)arg(line,2).toInt() : 25,
                    arg(line,3).length() ? (uint16_t)arg(line,3).toInt() : (uint16_t)HOMING_SPEED_STEPS_PER_SEC,
                    arg(line,4).length() ? (int)arg(line,4).toInt() : 10,
                    arg(line,5).length() ? arg(line,5).toFloat() : 20.0f);
        return;
    }
    if (cmd == "cycle") {
        if (!arg(line,2).length()) { Serial.println(F("  cycle <a> <b> [n] [speed]")); return; }
        doCycle((uint16_t)arg(line,1).toInt(), (uint16_t)arg(line,2).toInt(),
                arg(line,3).length() ? (int)arg(line,3).toInt() : 5, arg(line,4).length() ? (uint16_t)arg(line,4).toInt() : 0);
        return;
    }
    if (cmd == "linktest") {
        const bool countGiven = arg(line,1).length() && arg(line,1) != "work";
        doLinkTest(countGiven ? (uint32_t)arg(line,1).toInt() : 1000, arg(line,2) == "work" || arg(line,1) == "work");
        return;
    }
    if (cmd == "timeit") {
        if (!arg(line,1).length()) { Serial.println(F("  timeit <pos> [speed]")); return; }
        doTimeIt((uint16_t)arg(line,1).toInt(), arg(line,2).length() ? arg(line,2).toInt() : -1);
        return;
    }
    if (cmd == "mturn")  {
        if (!arg(line,1).length()) { Serial.println(F("  mturn <counts> [speed] — 4096 counts is one turn")); return; }
        doMTurn(arg(line,1).toInt(), arg(line,2).length() ? arg(line,2).toInt() : -1);
        return;
    }

    if (cmd == "w8")     {
        if (!bus.write8(target, (uint8_t)arg(line,1).toInt(), (uint8_t)arg(line,2).toInt())) fail("w8");
        else Serial.println(F("  written"));
        return;
    }
    if (cmd == "w16")    {
        if (!bus.write16(target, (uint8_t)arg(line,1).toInt(), (uint16_t)arg(line,2).toInt())) fail("w16");
        else Serial.println(F("  written"));
        return;
    }
    if (cmd == "endian") {
        bus.littleEndian(arg(line,1) != "hi");
        Serial.printf("  16-bit registers read %s-endian\n", bus.isLittleEndian() ? "little" : "big");
        return;
    }
    if (cmd == "trace")  {
        bus.trace(arg(line,1) == "on");
        Serial.printf("  trace %s\n", bus.tracing() ? "on" : "off");
        return;
    }

    Serial.printf("  ? %s — try `help`\n", cmd.c_str());
}

void setup() {
    Serial.begin(SERIAL_BAUD);
    // Native USB: the port only exists once a host opens it, and printing into a
    // port nobody has opened is how a banner gets lost. Wait, but not forever —
    // this board is often powered from a bench supply with no host at all.
    uint32_t until = millis() + 2000;
    while (!Serial && (int32_t)(millis() - until) < 0) delay(10);

    bus.begin(busBaud);
#ifdef PIN_ENDSTOP_HOME
    pinMode(PIN_ENDSTOP_HOME, INPUT_PULLUP);   // read only, by `stallhome`, to compare a stall with the switches
    pinMode(PIN_ENDSTOP_MAX, INPUT_PULLUP);
#endif
    banner();
    // The supply, said at once: a servo on 5 V answers every read and simply does not turn, which looks like a jam.
    uint8_t volt = 0;
    if (bus.read8(target, ST_REG_PRESENT_VOLTAGE, &volt) && volt)
        Serial.printf("  servo %u sees %.1fV%s\n", target, volt / 10.0f, volt < 60 ? " — BELOW the ST3215's 6 V minimum: it will not turn" : "");
}

void loop() {
    static String line;



    while (Serial.available()) {
        char c = Serial.read();
        if (watching) { watching = false; Serial.println(F("  (stopped)")); line = ""; continue; }
        if (c == '\r') continue;
        if (c == '\n') { Serial.printf("> %s\n", line.c_str()); handle(line); line = ""; continue; }
        // A backspace EDITS the line. It used to be stored as a character, so a corrected `sethome` arrived as "sethome"
        // plus an invisible DEL, echoed looking right and matched nothing (bench 2026-11-01). Other control bytes dropped.
        if (c == 0x08 || c == 0x7F) { if (line.length()) line.remove(line.length() - 1); continue; }
        if ((uint8_t)c < 0x20) continue;
        if (line.length() < 64) line += c;
    }

    if (watching && (int32_t)(millis() - nextTick) >= 0) {
        nextTick = millis() + 200;
        doRead();
    }
}
