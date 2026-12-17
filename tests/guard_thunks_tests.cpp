#include "guard_thunks.h"

#include <Windows.h>

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <thread>

namespace {

void Require(const bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        std::exit(1);
    }
}

struct Big {
    int a;
    int b;
    double c;
    float d;
};

// Methods of the shapes the game's low-level graphics object has: thiscall
// with int, float, reference and struct arguments; int, float, double, void
// and hidden-pointer struct returns.
class Target {
public:
    virtual ~Target() = default;
    virtual int Add(int x, int y) { return x + y + base; }
    virtual float Scale(float x) { return x * factor; }
    virtual double Mixed(int a, double b, float c, int d) { return a + b * c - d + base; }
    virtual Big MakeBig(int a, float d) { return Big{a, base, a * 0.5, d}; }
    virtual void Store(const Big& big, int extra) { stored = big.a + big.b + extra; }
    virtual int NoArgs() { return base * 2; }

    int base = 7;
    float factor = 1.5F;
    int stored = 0;
};

constexpr std::size_t kSlots = 7;  // the destructor occupies slot 0
std::uint32_t g_calls[kSlots]{};
std::uint32_t g_lastCaller = 0;
DWORD g_lastThread = 0;

void OnGuard(const std::uint32_t slot, const std::uint32_t caller) {
    if (slot < kSlots) {
        ++g_calls[slot];
    }
    g_lastCaller = caller;
    g_lastThread = GetCurrentThreadId();
}

// Hides the object's type from the optimizer so every call stays virtual.
Target* volatile g_object = nullptr;
Target* T() { return g_object; }

// Calls through the vtable the way the game does (a virtual call).
__declspec(noinline) int CallAdd(Target* t, int x, int y) { return t->Add(x, y); }

} // namespace

int main() {
    g_object = new Target();
    Target* target = T();
    void** originalVtable = *reinterpret_cast<void***>(target);
    void* replacements[kSlots]{};
    Require(pofps::guard::Build(originalVtable, kSlots, &OnGuard, replacements), "build");
    Require(!pofps::guard::Build(originalVtable, kSlots, &OnGuard, replacements),
            "second table accepted");
    // Point the object at a patched copy of its vtable.
    void* patched[kSlots];
    std::memcpy(patched, replacements, sizeof(patched));
    *reinterpret_cast<void***>(target) = patched;

    Require(CallAdd(T(), 3, 4) == 14, "int args");
    Require(g_calls[1] == 1, "Add guarded once");
    Require(g_lastCaller != 0, "caller recorded");
    Require(T()->Scale(2.0F) == 3.0F, "float arg and return");
    Require(std::fabs(T()->Mixed(1, 2.5, 2.0F, 3) - 10.0) < 1e-12, "mixed args, double return");
    const Big big = T()->MakeBig(4, 2.25F);
    Require(big.a == 4 && big.b == 7 && big.c == 2.0 && big.d == 2.25F, "struct return");
    T()->Store(big, 100);
    Require(T()->stored == 111, "reference arg");
    Require(T()->NoArgs() == 14, "no args");
    for (std::size_t slot = 1; slot < kSlots; ++slot) {
        Require(g_calls[slot] == 1, "every slot guarded exactly once");
    }

    // Another thread through the same thunks.
    int fromThread = 0;
    std::thread worker([&] { fromThread = CallAdd(T(), 10, 20); });
    worker.join();
    Require(fromThread == 37, "call from another thread");
    Require(g_lastThread != GetCurrentThreadId(), "callback ran on the calling thread");

    // Many calls keep the stack balanced (a leak would crash or corrupt).
    int sum = 0;
    for (int i = 0; i < 100000; ++i) {
        sum += CallAdd(T(), i, -i);
    }
    Require(sum == 700000, "stack balance over many calls");

    delete T();  // through the guarded destructor slot
    Require(g_calls[0] == 1, "destructor guarded");
    std::cout << "guard_thunks tests passed\n";
    return 0;
}
