// Offline tests: includes the implementation in an EXE, never attaches to the game.
#include "../../src/native/wsmod.cpp"
#include <cstdlib>
static int checks = 0;
static void Check(bool ok, const char* description) {
    if (!ok) { fprintf(stderr, "FAIL: %s\n", description); exit(1); }
    ++checks;
}
static XINPUT_STATE physical = {};
static DWORD WINAPI FakePad(DWORD, XINPUT_STATE* state) { *state = physical; return ERROR_SUCCESS; }
static int __fastcall FakeOverlap(void*, void*) { return 77; }
static void* __fastcall FakeInterface(void*, void*, void*) { return nullptr; }
struct FakeObject { unsigned char data[0xB0] = {}; };
static void Pointer(FakeObject& object, size_t offset, void* value) { memcpy(object.data+offset, &value, sizeof(value)); }
static void Integer(FakeObject& object, size_t offset, int value) { memcpy(object.data+offset, &value, sizeof(value)); }
static void TestInteraction() {
    using namespace InteractionFilter;
    FakeObject baseClass, childClass, unrelatedClass, actor, ownActor, component, otherComponent;
    void* chain[] = {&baseClass};
    Pointer(baseClass, 0x30, &baseClass); Integer(baseClass, 0x38, 0);
    Pointer(childClass, 0x30, chain); Integer(childClass, 0x38, 0);
    Integer(unrelatedClass, 0x38, -1);
    Pointer(actor, 0x10, &childClass);
    Pointer(component, 0x10, &baseClass); Pointer(component, 0xA0, &ownActor);
    Pointer(otherComponent, 0xA0, &actor);
    Check(IsA(&actor, &baseClass), "verified UE class-chain layout");
    original = FakeOverlap; interfaceLookup = FakeInterface;
    allowedClasses[0] = &baseClass; allowedClasses[1] = &baseClass; allowedClasses[2] = &baseClass;
    InterlockedExchangePointer(&hero, &ownActor); InterlockedExchangePointer(&sphereClass, &baseClass);
    InterlockedExchangePointer(&sphere, &component);
    Check(Filter(&component, &otherComponent) == 77, "registered sphere permits allowed owner");
    Check(Filter(&otherComponent, &component) == 77, "symmetric overlap arguments");
    Pointer(actor, 0x10, &unrelatedClass);
    Check(Filter(&component, &otherComponent) == 0, "registered sphere rejects unrelated owner");
    Check(Filter(&actor, &otherComponent) == 77, "unregistered components preserve original behavior");
    Pointer(otherComponent, 0xA0, &ownActor);
    Check(Filter(&component, &otherComponent) == 0, "reject hero self-overlap");
    Pointer(component, 0xA0, &actor);
    Check(Filter(&component, &otherComponent) == 77, "stale registration stops filtering");
    Clear(); Check(!Load(&sphere) && !Load(&hero), "map transition clears registration");
    Check(!InteractionFilter::Init(), "unsupported executable must not patch any callsite");
}
static void TestQuickGridGuard() {
    using namespace QuickGridGuard;
    Check(!Supported(reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr))), "grid guard rejects unsupported executable");
    constexpr size_t size = 0x11000;
    auto* code = static_cast<unsigned char*>(VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    Check(code != nullptr, "allocate isolated test code");
    auto native = reinterpret_cast<uintptr_t>(code + 0x490);
    constexpr unsigned char callee[] = {0x8B,0xC1,0x03,0xC2,0xC3}; // return the sum of the first two arguments
    memcpy(code + 0x490, callee, sizeof(callee));

    // Model both original call boundaries: r13 and r15 carry the respective
    // grids; the lookup still receives its ordinary rcx/rdx arguments.
    constexpr unsigned char enter[] = {0x41,0x55,0x41,0x57,0x48,0x83,0xEC,0x28,0x4D,0x8B,0xE8,0x4D,0x8B,0xF9};
    constexpr unsigned char leave[] = {0x48,0x83,0xC4,0x28,0x41,0x5F,0x41,0x5D,0xC3};
    constexpr size_t calls[] = {0x126, 0x165};
    constexpr Site sites[] = {kScore, kTarget};
    unsigned char* relays[] = {code + 0x590, code + 0x10490};
    Edit edits[2] = {};
    using FakeRange = int (*)(int, int, uintptr_t, uintptr_t);
    FakeRange ranges[2] = {};
    for (size_t i = 0; i < 2; ++i) {
        auto* call = code + calls[i];
        auto* entry = call - sizeof(enter);
        int32_t displacement = 0;
        memcpy(entry, enter, sizeof(enter));
        Check(Rel32(reinterpret_cast<uintptr_t>(call + 5), native, displacement), "place original test call");
        *call = 0xE8;
        memcpy(call + 1, &displacement, sizeof(displacement));
        memcpy(call + 5, leave, sizeof(leave));
        ranges[i] = reinterpret_cast<FakeRange>(entry);
        Check(LowBytes(reinterpret_cast<uintptr_t>(call)) == LowBytes(sites[i].lookupCall), "model original call alignment");
        Check(WriteRelay(relays[i], native, sites[i].gridTest), "build native grid relay");
        auto address = reinterpret_cast<uintptr_t>(call), relay = reinterpret_cast<uintptr_t>(relays[i]);
        Check(!Prepare(address, native, relay + 1, edits[i]), "reject relay that would change both instruction words");
        Check(Prepare(address, native, relay, edits[i]), "prepare aligned one-word call edit");
    }
    DWORD old = 0;
    Check(VirtualProtect(code, size, PAGE_EXECUTE_READ, &old) && FlushInstructionCache(GetCurrentProcess(), code, size), "publish offline test code");
    for (size_t i = 0; i < 2; ++i) {
        auto range = ranges[i];
        Check(range(19, 23, 0, 0) == 42, "original lookup ignores grid registers");
        Check(Swap(edits[i]), "install grid guard call redirect");
        Check(!Swap(edits[i]), "reject replacing a call that no longer has its original bytes");
        Check(range(19, 23, i == 0, i == 1) == 42, "valid grid preserves original lookup and arguments");
        Check(range(19, 23, i == 1, i == 0) == 0, "null grid returns native no-result even with the other register set");
        Check(Swap(edits[i], true) && range(19, 23, 0, 0) == 42, "roll back the first call if the second cannot be installed");
    }
    Check(VirtualFree(code, 0, MEM_RELEASE), "release offline test code");
}
static void TestInput() {
    physical.Gamepad.wButtons = XINPUT_GAMEPAD_A;
    physical.Gamepad.sThumbRX = 28000; physical.Gamepad.sThumbRY = -27000;
    g_menuOpen = g_mapOpen = g_battle = g_fight = 0;
    XINPUT_STATE state = {};
    Check(Handle(FakePad, 0, &state) == ERROR_SUCCESS, "proxy returns pad state");
    Check(state.Gamepad.sThumbRX == 28000 && state.Gamepad.sThumbRY == -27000, "right stick remains native");
    Check((state.Gamepad.wButtons & XINPUT_GAMEPAD_A) != 0, "A remains native, not mouse click");
    g_menuOpen = 1; g_tab = 2; g_sel = 0;
    for (UINT message : {WM_MOUSEMOVE, WM_LBUTTONDOWN, WM_RBUTTONDOWN, WM_MOUSEWHEEL}) {
        MenuProc(nullptr, message, 0, MAKELPARAM(200, 200));
        Check(g_menuOpen && g_tab == 2 && g_sel == 0, "mouse message cannot select/close/teleport");
    }
    MenuProc(nullptr, WM_APP+10, CMD_TABR, 0);
    Check(g_tab == 3, "keyboard/gamepad region command remains active");
    MenuProc(nullptr, WM_APP+10, CMD_CLOSE, 0);
    Check(!g_menuOpen, "keyboard/gamepad close command remains active");
}
int main() {
    TestInteraction(); TestQuickGridGuard(); TestInput();
    printf("PASS: %d offline native checks; no game process or player saves accessed\n", checks);
    return 0;
}
