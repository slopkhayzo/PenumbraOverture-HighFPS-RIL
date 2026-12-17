#include "matrix_arena.h"

#include <cmath>
#include <cstdlib>
#include <iostream>

namespace {

using namespace pofps;

void Require(const bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        std::exit(1);
    }
}

transform::Matrix Translation(const float x, const float y, const float z) {
    transform::Matrix m = transform::Identity();
    m.values[3] = x;
    m.values[7] = y;
    m.values[11] = z;
    return m;
}

clock::Sample Sample(const std::uint64_t older, const std::uint64_t newer, const double alpha) {
    clock::Sample s{};
    s.kind = clock::SampleKind::interpolated;
    s.olderSerial = older;
    s.newerSerial = newer;
    s.alpha = alpha;
    return s;
}

void Capture(arena::Arena& a, const void* object, const transform::Matrix& m) {
    arena::Slot* slot = a.FindOrAdd(object);
    Require(slot != nullptr, "slot");
    slot->rawModel = slot->model = m;
    slot->rawNull = slot->modelNull = m;
    slot->hasModel = slot->hasNull = true;
    slot->hasInverse = true;
}

void TestArena() {
    arena::Arena a;
    int objects[3]{};
    arena::Slot* first = a.FindOrAdd(&objects[0]);
    Require(first != nullptr && first->object == &objects[0], "add");
    Require(a.FindOrAdd(&objects[0]) == first, "same slot for same object");
    Require(a.Find(&objects[1]) == nullptr, "missing object");
    arena::Slot* second = a.FindOrAdd(&objects[1]);
    Require(second != first && a.Size() == 2, "second slot");
    Require(a.Find(&objects[0]) == first, "slots do not move");
    a.Clear(5);
    Require(a.Size() == 0 && a.Find(&objects[0]) == nullptr && a.TickSerial() == 5, "clear");
    // Many objects: lookups stay right through collisions.
    static int many[5000];
    for (int& o : many) {
        Require(a.FindOrAdd(&o) != nullptr, "bulk add");
    }
    for (int& o : many) {
        Require(a.Find(&o) != nullptr && a.Find(&o)->object == &o, "bulk find");
    }
}

void TestStore() {
    arena::Store store;
    int moving = 0;
    int still = 0;
    int jumping = 0;
    int fresh = 0;
    {
        arena::Arena& back = store.BeginBuild(10);
        Capture(back, &moving, Translation(0, 0, 0));
        Capture(back, &still, Translation(5, 0, 0));
        Capture(back, &jumping, Translation(0, 0, 0));
        store.Publish();
    }
    {
        arena::Arena& back = store.BeginBuild(11);
        Capture(back, &moving, Translation(1, 0, 0));
        Capture(back, &still, Translation(5, 0, 0));
        Capture(back, &jumping, Translation(100, 0, 0));  // a teleport
        Capture(back, &fresh, Translation(3, 0, 0));
        store.Publish();
    }
    arena::FrameResult r = store.Interpolate(Sample(10, 11, 0.25));
    Require(r.serialsMatch, "serials match");
    Require(r.interpolated == 1 && r.unchanged == 1 && r.snapped == 2, "counts");
    const arena::Slot* m = store.Front()->Find(&moving);
    Require(std::fabs(m->model.values[3] - 0.25F) < 1e-5F, "moving interpolated");
    Require(std::fabs(m->modelNull.values[3] - 0.25F) < 1e-5F, "null variant interpolated");
    Require(std::fabs(m->inverse.values[3] + 0.25F) < 1e-5F, "inverse of the shown matrix");
    Require(store.Front()->Find(&jumping)->model.values[3] == 100.0F, "teleport snaps");
    Require(store.Front()->Find(&fresh)->model.values[3] == 3.0F, "new object shows its state");

    // A sample for another pair (catch-up ticks without a list) shows the
    // front state as captured.
    r = store.Interpolate(Sample(11, 12, 0.5));
    Require(!r.serialsMatch, "serial mismatch detected");
    Require(store.Front()->Find(&moving)->model.values[3] == 1.0F, "mismatch shows the front state");

    // The third build reuses the oldest arena, never the front or previous.
    arena::Arena& third = store.BeginBuild(12);
    Require(&third != store.Front() && &third != store.Previous(), "oldest arena reused");
    Require(store.Back() == &third, "back arena");
}

} // namespace

int main() {
    TestArena();
    TestStore();
    std::cout << "matrix_arena tests passed\n";
    return 0;
}
