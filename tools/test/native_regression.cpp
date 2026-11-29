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
    TestInteraction(); TestInput();
    printf("PASS: %d offline native checks; no game process or player saves accessed\n", checks);
    return 0;
}
