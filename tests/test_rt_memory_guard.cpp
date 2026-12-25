// Whether there is memory for the ray tracing (rt_memory_guard.hpp).
#include <catch_amalgamated.hpp>

#include "rendering/rt_memory_guard.hpp"
#include "rendering/rt_trace_scale.hpp"

using namespace wowee::rendering::rt_memory;

TEST_CASE("the estimate matches what /mem measured", "[rt_memory]") {
    // Orgrimmar at 1080p, 8x MSAA, Full mode, hardware tracer: 5.75 million
    // triangles, and /mem said 1122 MB on the GPU - before the trace's result
    // and point images went to one for both frame slots and its raw image to
    // RGBA8 (memory (6): 20 bytes a trace texel, some 40 MB here, less).
    const Need n = estimate(5'750'000, 1920, 1080, 8, 1.0f, true, true);
    CHECK(n.gpu / kMiB > 1000);
    CHECK(n.gpu / kMiB < 1200);
    // Half resolution, no MSAA, no probes: a phone's settings take far less.
    const Need phone = estimate(5'750'000, 1280, 720, 1, 0.5f, false, false);
    CHECK(phone.gpu < n.gpu * 6 / 10);
}

TEST_CASE("the trace images' share of the estimate goes with the trace scale squared", "[rt_memory]") {
    const uint64_t pixels = 1920ull * 1080ull;
    const uint64_t full = estimate(0, 1920, 1080, 1, 1.0f, false, false).gpu;
    const uint64_t base = full - pixels * 62;  // what does not scale
    CHECK(estimate(0, 1920, 1080, 1, 0.5f, false, false).gpu - base == pixels * 62 / 4);
    const uint64_t tenth = estimate(0, 1920, 1080, 1, 0.1f, false, false).gpu - base;
    CHECK(tenth > pixels * 62 / 101);
    CHECK(tenth < pixels * 62 / 99);
    CHECK(estimate(0, 1920, 1080, 1, 0.73f, false, false).gpu > estimate(0, 1920, 1080, 1, 0.5f, false, false).gpu);
    // Out of the slider's range it is held to it.
    CHECK(estimate(0, 1920, 1080, 1, 2.0f, false, false).gpu == full);
    CHECK(estimate(0, 1920, 1080, 1, 0.0f, false, false).gpu == base + tenth);
}

TEST_CASE("the trace size per axis is the scene's times the scale, rounded up", "[rt_memory]") {
    namespace rt = wowee::rendering::rt_trace;
    // 50 % is the half resolution it always was: (size + 1) / 2.
    for (uint32_t w : {1u, 2u, 1279u, 1280u, 1921u, 2559u}) {
        INFO(w);
        CHECK(rt::traceSize(w, 0.5f) == (w + 1) / 2);
        CHECK(rt::traceSize(w, 1.0f) == w);
    }
    // A tenth of an odd size, rounded up so every pixel has a texel.
    CHECK(rt::traceSize(1921, 0.1f) == 193);
    CHECK(rt::traceSize(1079, 0.1f) == 108);
    CHECK(rt::traceSize(1920, 0.1f) == 192);
    CHECK(rt::traceSize(5, 0.1f) == 1);
    CHECK(rt::traceSize(1, 0.1f) == 1);
    CHECK(rt::traceSize(1001, 0.73f) == 731);
    // Held to the slider's range.
    CHECK(rt::traceSize(1000, 0.05f) == 100);
    CHECK(rt::traceSize(1000, 1.5f) == 1000);
}

TEST_CASE("the trace resolution's percent and the old full-resolution switch", "[rt_memory][settings]") {
    namespace rt = wowee::rendering::rt_trace;
    CHECK(rt::percentFromFullResolution(true) == 100);
    CHECK(rt::percentFromFullResolution(false) == 50);
    CHECK(rt::clampPercent(5) == 10);
    CHECK(rt::clampPercent(150) == 100);
    CHECK(rt::clampPercent(73) == 73);
    CHECK(rt::scaleOf(50) == 0.5f);
    CHECK(rt::scaleOf(100) == 1.0f);
    CHECK(rt::scaleOf(10) == Catch::Approx(0.1f));
    CHECK(rt::kDefaultPercent == 50);
}

TEST_CASE("switching on is refused where the graphics budget will not hold it", "[rt_memory]") {
    Snapshot s;
    s.gpuBudget = 2000 * kMiB;
    s.gpuUsage = 1500 * kMiB;
    s.ramTotal = 16384 * kMiB;
    s.ramAvailable = 8000 * kMiB;
    Need n;
    n.gpu = 600 * kMiB;
    const Verdict v = judgeEnable(s, n);
    CHECK(v.what == Short::Gpu);
    CHECK(v.needed == 600 * kMiB);
    CHECK(v.available == 500 * kMiB);
    n.gpu = 400 * kMiB;
    CHECK(judgeEnable(s, n).what == Short::None);
}

TEST_CASE("a device heap the driver gives no budget is left out of the GPU sums", "[rt_memory]") {
    // NVIDIA (vulkaninfo, a process that allocates nothing): heap 0 the card's
    // 8 GB, heap 2 the 214 MB host-visible window with driver budget 0 and
    // usage 214 MB; VMA shows that heap's budget as 80 % = 171 MB.
    const uint64_t heap0Budget = 7000 * kMiB, heap0Usage = 1500 * kMiB;
    const uint64_t heap2Budget = 171 * kMiB, heap2Usage = 214 * kMiB;
    auto heap = [](uint64_t size, bool largest, uint64_t budget, uint64_t usage, bool known, uint64_t driverBudget,
                   uint64_t driverUsage) {
        DeviceHeap h;
        h.size = size;
        h.largest = largest;
        h.budget = budget;
        h.usage = usage;
        h.driverKnown = known;
        h.driverBudget = driverBudget;
        h.driverUsage = driverUsage;
        return h;
    };
    const DeviceHeap card = heap(8192 * kMiB, true, heap0Budget, heap0Usage, true, 7000 * kMiB, heap0Usage);
    const DeviceHeap window = heap(214 * kMiB, false, heap2Budget, heap2Usage, true, 0, heap2Usage);
    Snapshot s;
    addDeviceHeap(s, card);
    addDeviceHeap(s, window);
    CHECK(s.gpuBudget == heap0Budget);
    CHECK(s.gpuUsage == heap0Usage);
    // The 43 MB the window's figures took off the free memory are back.
    Need n;
    n.gpu = 5500 * kMiB;
    CHECK(judgeEnable(s, n).what == Short::None);
    Snapshot old;
    old.gpuBudget = heap0Budget + heap2Budget;
    old.gpuUsage = heap0Usage + heap2Usage;
    CHECK(judgeEnable(old, n).what == Short::Gpu);
    CHECK(judgeEnable(old, n).available == 5457 * kMiB);

    // Without the driver's own figures (no VK_EXT_memory_budget: VMA's
    // estimate) every device heap counts, as before.
    Snapshot est;
    addDeviceHeap(est, heap(8192 * kMiB, true, heap0Budget, heap0Usage, false, 0, 0));
    addDeviceHeap(est, heap(214 * kMiB, false, heap2Budget, heap2Usage, false, 0, 0));
    CHECK(est.gpuBudget == heap0Budget + heap2Budget);
    CHECK(est.gpuUsage == heap0Usage + heap2Usage);
    // A heap the driver does give a budget counts with VMA's figures.
    Snapshot two;
    addDeviceHeap(two, heap(512 * kMiB, false, 300 * kMiB, 100 * kMiB, true, 256 * kMiB, 100 * kMiB));
    CHECK(two.gpuBudget == 300 * kMiB);
    CHECK(two.gpuUsage == 100 * kMiB);
}

TEST_CASE("after an RT switch the driver's small budget on the window heap still leaves it out", "[rt_memory]") {
    // x8 (V895 (b)): right after ray tracing is switched the NVIDIA driver
    // gives heap 2 (214 MB) a budget of 1 to 4 MB for a while, its usage
    // still 210-213 MB - /mem '213 of 1 MB'. VMA passes a non-zero budget
    // through, so the old budget-0 rule counted it again: 212 MB less free.
    DeviceHeap card;
    card.size = 8192 * kMiB;
    card.largest = true;
    card.budget = card.driverBudget = 7000 * kMiB;
    card.usage = card.driverUsage = 1500 * kMiB;
    card.driverKnown = true;
    DeviceHeap window;
    window.size = 214 * kMiB;
    window.budget = window.driverBudget = 1 * kMiB;
    window.usage = window.driverUsage = 213 * kMiB;
    window.driverKnown = true;
    CHECK(driverHeldHeap(window));
    Snapshot s;
    addDeviceHeap(s, card);
    addDeviceHeap(s, window);
    CHECK(s.gpuBudget == 7000 * kMiB);
    CHECK(s.gpuUsage == 1500 * kMiB);
    // At RT 0: 210 of 4 MB - the budget far below the usage.
    window.budget = window.driverBudget = 4 * kMiB;
    window.usage = window.driverUsage = 210 * kMiB;
    CHECK(driverHeldHeap(window));
    // The whole heap counted in use leaves it out whatever its budget.
    window.budget = window.driverBudget = 180 * kMiB;
    window.usage = window.driverUsage = 214 * kMiB;
    CHECK(driverHeldHeap(window));
    // A small heap this process really uses part of, with a fitting budget,
    // still counts.
    window.budget = window.driverBudget = 170 * kMiB;
    window.usage = window.driverUsage = 120 * kMiB;
    CHECK_FALSE(driverHeldHeap(window));
    // The card's own memory (the largest heap) counts even when it is full
    // and over its budget: that shortage is the guard's whole point.
    card.budget = card.driverBudget = 1000 * kMiB;
    card.usage = card.driverUsage = 8192 * kMiB;
    CHECK_FALSE(driverHeldHeap(card));
    Snapshot full;
    addDeviceHeap(full, card);
    CHECK(full.gpuUsage == 8192 * kMiB);
    // Without the driver's figures nothing is left out.
    window.driverKnown = false;
    window.budget = 1 * kMiB;
    window.usage = 213 * kMiB;
    CHECK_FALSE(driverHeldHeap(window));
}

TEST_CASE("on shared memory the GPU's share comes out of the RAM", "[rt_memory]") {
    Snapshot s;  // no budget known
    s.ramTotal = 8192 * kMiB;
    s.ramAvailable = 1600 * kMiB;  // 1024 reserved: 576 to spare
    Need n;
    n.gpu = 500 * kMiB;
    n.ram = 50 * kMiB;
    CHECK(judgeEnable(s, n).what == Short::None);  // a discrete card's memory is its own
    s.unified = true;
    const Verdict v = judgeEnable(s, n);
    CHECK(v.what == Short::None);
    n.gpu = 600 * kMiB;
    const Verdict w = judgeEnable(s, n);
    CHECK(w.what == Short::Ram);
    CHECK(w.needed == 650 * kMiB);
    // What was compared: the RAM above the reserve, and the reserve beside it.
    CHECK(w.available == 576 * kMiB);
    CHECK(w.reserve == 1024 * kMiB);
}

TEST_CASE("the system saying it is short refuses and offers", "[rt_memory]") {
    Snapshot s;
    s.ramTotal = 8192 * kMiB;
    s.ramAvailable = 6000 * kMiB;
    s.systemLow = true;
    CHECK(judgeEnable(s, Need{}).what == Short::Ram);
    CHECK(ramCritical(s));
    s.systemLow = false;
    CHECK_FALSE(ramCritical(s));
    s.ramAvailable = 400 * kMiB;  // under half the 1024 reserved
    CHECK(ramCritical(s));
    CHECK(ramReserve(1024 * kMiB) == 256 * kMiB);
    CHECK(ramReserve(65536 * kMiB) == 1024 * kMiB);  // an eighth, but never over a gigabyte
}

// U11: on iOS what is available is the app's own headroom before the system
// ends it (os_proc_available_memory); the system's eighth of a 12 GB phone
// taken off it again refused every switch-on. Only a small margin is kept.
TEST_CASE("an app's own headroom keeps a margin, not the system's reserve", "[rt_memory]") {
    Snapshot s;
    s.unified = true;
    s.ramTotal = 11722 * kMiB;
    s.ramAvailable = 691 * kMiB;
    s.ramIsAppHeadroom = true;
    Need n;
    n.gpu = 213 * kMiB;
    n.ram = 50 * kMiB;  // the user's 263 MB
    CHECK(judgeEnable(s, n).what == Short::None);
    CHECK(usableRam(s) == 691 * kMiB - kAppHeadroomMargin);
    CHECK_FALSE(ramCritical(s));
    n.gpu = 600 * kMiB;
    const Verdict v = judgeEnable(s, n);
    CHECK(v.what == Short::Ram);
    CHECK(v.available == 691 * kMiB - kAppHeadroomMargin);
    CHECK(v.reserve == kAppHeadroomMargin);
    s.ramAvailable = 100 * kMiB;
    CHECK(ramCritical(s));
    // The same numbers as the system's free RAM keep the system's reserve.
    s.ramIsAppHeadroom = false;
    s.ramAvailable = 691 * kMiB;
    n.gpu = 213 * kMiB;
    CHECK(judgeEnable(s, n).what == Short::Ram);
}

TEST_CASE("the refusal says what could be used and what was kept free", "[rt_memory]") {
    Refusal r;
    r.reason = Reason::RamShort;
    r.needed = 263 * kMiB;
    r.available = 531 * kMiB;
    r.reserve = 160 * kMiB;
    const std::string de = message(r, true);
    CHECK(de.find("263 MB") != std::string::npos);
    CHECK(de.find("nutzbar 531 MB") != std::string::npos);
    CHECK(de.find("160 MB") != std::string::npos);
    const std::string en = message(r, false);
    CHECK(en.find("531 MB can be used") != std::string::npos);
    CHECK(en.find("160 MB are kept free") != std::string::npos);
}

TEST_CASE("the dialog says what ran out and how much, in German for deDE", "[rt_memory]") {
    Refusal r;
    r.reason = Reason::GpuBudget;
    r.needed = 600 * kMiB;
    r.available = 500 * kMiB;
    const std::string en = message(r, false);
    CHECK(en.find("graphics memory") != std::string::npos);
    CHECK(en.find("600 MB") != std::string::npos);
    CHECK(en.find("500 MB") != std::string::npos);
    const std::string de = message(r, true);
    CHECK(de.find("Grafikspeicher") != std::string::npos);
    CHECK(de.find("600 MB") != std::string::npos);
    for (Reason why : {Reason::RamShort, Reason::OutOfDeviceMemory, Reason::OutOfHostMemory, Reason::RamCritical,
                       Reason::PreviousSession}) {
        r.reason = why;
        CHECK_FALSE(message(r, false).empty());
        CHECK_FALSE(message(r, true).empty());
        CHECK(message(r, true) != message(r, false));
    }
}

#include "core/rt_session_marker.hpp"
#include <cstdio>
#include <filesystem>
#include "test_temp.hpp"

TEST_CASE("the session marker keeps the last numbers and a clean exit takes it away", "[rt_memory]") {
    namespace rs = wowee::core::rt_session;
    const std::string file = (wowee::test::tempRoot() / "wowee_rt_session_test.marker").string();
    rs::clear(file);
    CHECK_FALSE(rs::read(file).has_value());
    rs::write(file, {1234, 900, 4321});
    const auto n = rs::read(file);
    REQUIRE(n.has_value());
    CHECK(n->availableMB == 1234);
    CHECK(n->tracingMB == 900);
    CHECK(n->privateMB == 4321);
    rs::clear(file);
    CHECK_FALSE(rs::read(file).has_value());
}
