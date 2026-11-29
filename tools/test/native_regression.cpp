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
static void TestSaveAbi() {
    int key = 0;
    InterlockedExchangePointer(&Runtime()->ownerLua, &key);
    Check(wsmod_save_fixed(&key) == 3, "fixed save refuses unsupported executable, returns retry stack count");
    Check(wsmod_save_fixed(nullptr) == 2, "fixed save rejects nonowner without touching game state");
    InterlockedExchangePointer(&Runtime()->ownerLua, nullptr);
}
static void Put(const wchar_t* path, const char* text) {
    FILE* file = nullptr;
    Check(_wfopen_s(&file, path, L"wb") == 0 && file, "open private test fixture");
    Check(fwrite(text, 1, strlen(text), file) == strlen(text), "write private test fixture");
    fclose(file);
}
static bool Contains(const wchar_t* path, const char* text) {
    FILE* file = nullptr; char buffer[64] = {};
    if (_wfopen_s(&file, path, L"rb") != 0 || !file) return false;
    fread(buffer, 1, sizeof(buffer)-1, file); fclose(file);
    if (strcmp(buffer, text) != 0) fwprintf(stderr, L"fixture %ls contains '%hs', expected '%hs'\n", path, buffer, text);
    return strcmp(buffer, text) == 0;
}
static void TestPublication() {
    using namespace FixedTimerSave;
    wchar_t temporary[MAX_PATH] = {}, directory[MAX_PATH] = {};
    Check(GetTempPathW(MAX_PATH, temporary) > 0, "get offline fixture directory");
    swprintf_s(directory, L"%lswsmod-test-%lu-%llu", temporary, GetCurrentProcessId(), GetTickCount64());
    Check(CreateDirectoryW(directory, nullptr) != FALSE, "create exclusive offline fixture directory");
    Attempt attempt{}; attempt.stages = 2;
    for (unsigned i = 0; i < 2; ++i) {
        auto& file = attempt.file[i];
        swprintf_s(file.target, L"%ls\\%u.txt", directory, i);
        swprintf_s(file.temp, L"%ls\\%u.tmp", directory, i);
        file.ready = file.created = true;
        Put(file.target, "old"); Put(file.temp, "new");
    }
    Check(Publish(attempt), "publish both files successfully");
    Check(Contains(attempt.file[0].target, "new") && Contains(attempt.file[1].target, "new"), "new slot and config agree");
    attempt.error = 0;
    for (auto& file : attempt.file) { file.ready = file.created = true; Put(file.temp, "rollback candidate"); }
    HANDLE lock = CreateFileW(attempt.file[1].target, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    Check(lock != INVALID_HANDLE_VALUE, "lock only private config fixture");
    Check(!Publish(attempt), "config publication failure is reported");
    if (attempt.fatal || attempt.error == 0) fwprintf(stderr, L"rollback failure: error=%lu fatal=%d fixture=%ls\n", attempt.error, attempt.fatal ? 1 : 0, directory);
    Check(attempt.error != 0 && !attempt.fatal, "config lock does not cause fatal rollback failure");
    CloseHandle(lock);
    Check(Contains(attempt.file[0].target, "new") && Contains(attempt.file[1].target, "new"), "config failure rolls back prior slot");
    for (auto& file : attempt.file) { DeleteFileW(file.temp); DeleteFileW(file.target); }
    Check(RemoveDirectoryW(directory) != FALSE, "remove only exclusive offline fixture directory");
}
int main() {
    TestInteraction(); TestInput(); TestSaveAbi(); TestPublication();
    printf("PASS: %d offline native checks; no game process or player saves accessed\n", checks);
    return 0;
}
