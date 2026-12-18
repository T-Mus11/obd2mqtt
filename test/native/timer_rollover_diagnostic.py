"""Reproduce the M2d timer bug and evaluate two isolated fixes; no hardware.
Run at repository root: python3 test/native/timer_rollover_diagnostic.py
This is a diagnostic of the pinned baseline, not a passing regression gate
for future firmware: the original failure is an expected assertion.
"""
from pathlib import Path
import re
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
poller = (root / "src/poller.cpp").read_text()
presence = (root / "src/ble_presence.cpp").read_text()

# Extract the exact production comparisons, fail loudly if the code changes.
retry = re.search(r"if \(msUntilNextDue\(now\) == 0 && (\(int32_t\)\(now - nextConnectTry\) >= 0)\)", poller)
status = re.search(r'd\["ble"\]\["next_try_s"\] = (.*);', poller)
scan = re.search(r"if \((\(int32_t\)\(now - nextScanAt\) < 0)\) return;", presence)
pid = re.search(r"return (s\.lastPoll == 0 \|\| now - s\.lastPoll >= p\.interval \* 1000UL);", poller)
if not all((retry, status, scan, pid)):
    raise SystemExit("Baseline changed; review and update diagnostic.")
assert poller.count("nextConnectTry = 0;") == 5
assert "nextScanAt = 0;" in presence

source = r"""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
using u32 = uint32_t;
using u64 = uint64_t;
constexpr u64 HALF = 1ULL << 31, WRAP = 1ULL << 32;
constexpr u64 DAY = 86400000ULL, YEAR = 365 * DAY;
constexpr u64 MINUTE = 60000ULL, BACKOFF = 10 * MINUTE;
static_assert(sizeof(u32) == 4 && sizeof(int32_t) == 4, "32-bit clock");

bool original(u32 now, u32 nextConnectTry) { return @RETRY@; }
int32_t originalWait(u32 now, u32 nextConnectTry) { return @STATUS@; }
bool originalScan(u32 now, u32 nextScanAt) { return !(@SCAN@); }
bool originalPid(u32 now, u32 last, u32 interval) {
    struct { u32 lastPoll; } s{last};
    struct { u32 interval; } p{interval};
    return @PID@;
}
// Prior suggestion: interpret zero as "retry immediately".
bool zeroGuard(u32 now, u32 next) { return next == 0 || original(now, next); }

// Candidate contract, not production implementation: use actual 64-bit
// monotonic milliseconds (esp_timer_get_time()/1000 on ESP32), not a cast
// of millis(). Zero on this clock means no backoff, i.e. due immediately.
struct Retry64 {
    u64 deadline = 0;
    void clear() { deadline = 0; }
    void arm(u64 now, u64 delay) { deadline = now + delay; }
    bool ready(u64 now) const { return now >= deadline; }
    u64 remaining(u64 now) const { return ready(now) ? 0 : deadline - now; }
};
int main() {
    std::puts("Immediate connection/reset, nextConnectTry == 0:");
    std::puts("uptime_ms, original, zero_guard, monotonic64, old_wait_s");
    for (u64 t : {u64(0), DAY, HALF-1, HALF, HALF+1, 25*DAY,
                  WRAP-1, WRAP, WRAP+1, 50*DAY, 75*DAY,
                  100*DAY, 365*DAY}) {
        Retry64 fixed;
        bool old = original(u32(t), 0);
        assert(old == ((t % WRAP) < HALF));
        assert(zeroGuard(u32(t), 0) && fixed.ready(t));
        assert(fixed.remaining(t) == 0);
        std::printf("%llu,%d,%d,%d,%d\n", (unsigned long long)t,
                    old, zeroGuard(u32(t), 0), fixed.ready(t),
                    int(originalWait(u32(t), 0)));
    }
    // A real 600s wait crossing the signed boundary and a real wrap.
    for (u64 cycle = 0; cycle <= 7; ++cycle) {
        for (u64 t : {cycle*WRAP + HALF - BACKOFF/2,
                      (cycle+1)*WRAP - BACKOFF/2}) {
            Retry64 fixed;
            fixed.arm(t, BACKOFF);
            for (u64 off : {u64(0), BACKOFF-1, BACKOFF, BACKOFF+1}) {
                bool due = off >= BACKOFF;
                assert(original(u32(t+off), u32(t+BACKOFF)) == due);
                assert(zeroGuard(u32(t+off), u32(t+BACKOFF)) == due);
                assert(fixed.ready(t+off) == due);
                assert(fixed.remaining(t+off) == (due ? 0 : BACKOFF-off));
            }
        }
    }
    std::puts("PASS: 64 normal boundary/deadline cases across 8 cycles");
    // A computed deadline of exactly zero is NOT an inactive timer.
    u64 t = WRAP - BACKOFF;
    Retry64 fixed;
    fixed.arm(t, BACKOFF);
    assert(!original(u32(t), 0));
    assert(zeroGuard(u32(t), 0));  // early retry, by ten minutes
    assert(!fixed.ready(t) && !fixed.ready(WRAP-1) && fixed.ready(WRAP));
    std::puts("REPRO: zero guard skips a real 600s backoff at exact rollover");
    // Deadlines are not cleared on successful legacy polling. After half a
    // wrap, a stale nonzero deadline blocks even with the minimal patch.
    u64 d = 1000000;
    fixed.arm(0, d);
    assert(original(u32(d+HALF-1), u32(d)));
    assert(!original(u32(d+HALF), u32(d)));
    assert(!zeroGuard(u32(d+HALF), u32(d)));
    assert(fixed.ready(d+HALF) && fixed.ready(d+WRAP+HALF));
    std::puts("REPRO: stale nonzero deadline blocks original and zero guard");
    // Merely widening a wrapped millis() result cannot reconstruct uptime.
    u64 widenedDeadline = u64(u32(WRAP-1000)) + 1000;
    assert(u64(u32(WRAP+1)) < widenedDeadline);
    std::puts("REPRO: uint64_t cast of millis() is not a monotonic 64-bit clock");
    // BLE presence scheduler has its own independent zero sentinel.
    assert(originalScan(u32(HALF-1), 0));
    assert(!originalScan(u32(HALF), 0));
    assert(originalScan(u32(WRAP), 0));
    std::puts("REPRO: BLE scan scheduling after config reset at half-wrap");
    // PID elapsed time is modulo; it is fine across an ordinary rollover,
    // but exact-zero timestamp and inactivity >= one wrap are ambiguous.
    assert(!originalPid(u32(WRAP+500), u32(WRAP-1000), 120));
    assert(originalPid(u32(WRAP+119000), u32(WRAP-1000), 120));
    assert(originalPid(u32(WRAP+1), 0, 120));
    assert(!originalPid(u32(WRAP+1500), 1000, 120));
    std::puts("REPRO: PID timestamp zero and full-wrap stale age");
    // A real 64-bit PID age with explicit validity resolves both cases.
    auto pidDue64 = [](u64 now, u64 last, bool sampled, u64 period) {
        return !sampled || now - last >= period;
    };
    assert(!pidDue64(WRAP+1, WRAP, true, 120000));
    assert(pidDue64(WRAP+1500, 1000, true, 120000));
    assert(pidDue64(WRAP+1, 0, false, 120000));
    // The scan's next deadline has the same 64-bit contract.
    fixed.clear();
    assert(fixed.ready(HALF) && fixed.ready(WRAP+HALF));
    fixed.arm(WRAP-15000, 30000);
    assert(!fixed.ready(WRAP+14999) && fixed.ready(WRAP+15000));
    std::puts("PASS: candidate PID age and BLE scan deadline");
    // Simulate 365 days of legacy/one-shot starts every 10 minutes.
    // Reinitializing nextConnectTry=0 models enable, force, config and
    // alternate session start; the other Poller gates are not simulated.
    unsigned total = 0, blocked = 0;
    for (u64 now = 0; now < YEAR; now += BACKOFF) {
        ++total;
        if (!original(u32(now), 0)) ++blocked;
        fixed.clear();
        assert(fixed.ready(now));
        fixed.arm(now, BACKOFF);
        assert(!fixed.ready(now+BACKOFF-1));
        assert(fixed.ready(now+BACKOFF));
    }
    assert(total == 52560 && blocked > 0);
    std::printf("365d / 10min: %u starts, original blocked %u, candidate blocked 0\n", total, blocked);
    // Session copy / restoration must preserve actual backoff, including
    // a deadline that would have wrapped through zero in millis().
    fixed.arm(WRAP-BACKOFF, BACKOFF);
    Retry64 saved = fixed;
    fixed.clear();
    assert(fixed.ready(WRAP-BACKOFF+1));
    fixed = saved;
    assert(!fixed.ready(WRAP-1) && fixed.ready(WRAP));
    std::puts("PASS: candidate session reset and restore");
    return 0;
}
"""
for marker, expr in (("@RETRY@", retry[1]), ("@STATUS@", status[1]), ("@SCAN@", scan[1]), ("@PID@", pid[1])):
    source = source.replace(marker, expr)
with tempfile.TemporaryDirectory() as tmp:
    cpp = Path(tmp) / "timer.cpp"
    binary = Path(tmp) / "timer"
    cpp.write_text(source)
    subprocess.run(["g++", "-std=c++11", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=undefined", "-fno-sanitize-recover=all",
                    str(cpp), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
