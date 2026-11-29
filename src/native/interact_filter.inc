// Reconstructed v4.46 interaction-sphere filter for game v1.24.32.
// Only the separately registered sphere is filtered; all other overlap calls
// retain the game's original behavior. Unknown executable builds fail closed.
namespace InteractionFilter {
using Overlap = int (__fastcall*)(void*, void*);
using ClassGetter = void* (__fastcall*)();
using InterfaceLookup = void* (__fastcall*)(void*, void*, void*);
static Overlap original = nullptr;
static InterfaceLookup interfaceLookup = nullptr;
static void* allowedClasses[3] = {};
static void* allowedInterface = nullptr;
static PVOID volatile sphere = nullptr, hero = nullptr, sphereClass = nullptr;
static bool attempted = false, ready = false;
static void* relay = nullptr;

template<class T> static bool Read(uintptr_t address, T& value) {
    SIZE_T count = 0;
    return address && ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(address),
        &value, sizeof(value), &count) && count == sizeof(value);
}
static void* Load(PVOID volatile* pointer) { return InterlockedCompareExchangePointer(pointer, nullptr, nullptr); }
static void Clear() {
    InterlockedExchangePointer(&sphere, nullptr);
    InterlockedExchangePointer(&hero, nullptr);
    InterlockedExchangePointer(&sphereClass, nullptr);
}
static bool ValidSphere(void* component, void* owner, void* klass) {
    void* actualClass = nullptr; void* actualOwner = nullptr;
    return component && owner && klass && Read(reinterpret_cast<uintptr_t>(component) + 0x10, actualClass) &&
        Read(reinterpret_cast<uintptr_t>(component) + 0xA0, actualOwner) && actualClass == klass && actualOwner == owner;
}
static bool IsA(void* object, void* baseClass) {
    void* klass = nullptr; uintptr_t chain = 0, expected = 0, member = 0;
    int index = -1, count = -1;
    if (!object || !baseClass || !Read(reinterpret_cast<uintptr_t>(object) + 0x10, klass) || !klass ||
        !Read(reinterpret_cast<uintptr_t>(baseClass) + 0x38, index) || index < 0 || index > 4096 ||
        !Read(reinterpret_cast<uintptr_t>(klass) + 0x38, count) || index > count ||
        !Read(reinterpret_cast<uintptr_t>(klass) + 0x30, chain) || !chain ||
        !Read(reinterpret_cast<uintptr_t>(baseClass) + 0x30, expected) ||
        !Read(chain + static_cast<uintptr_t>(index) * sizeof(void*), member)) return false;
    return member == expected;
}
static int __fastcall Filter(void* a, void* b) {
    void* registered = Load(&sphere); void* owner = Load(&hero); void* klass = Load(&sphereClass);
    if (!registered || (a != registered && b != registered) || !ValidSphere(registered, owner, klass))
        return original(a, b);
    void* otherOwner = nullptr;
    auto other = reinterpret_cast<uintptr_t>(a == registered ? b : a);
    if (!Read(other + 0xA0, otherOwner) || !otherOwner || otherOwner == owner) return 0;
    for (void* allowed : allowedClasses) if (IsA(otherOwner, allowed)) return original(a, b);
    if (interfaceLookup(otherOwner, allowedInterface, nullptr)) return original(a, b);
    return 0;
}
static bool Bytes(uintptr_t address, const unsigned char* expected, size_t size) {
    unsigned char buffer[32] = {}; SIZE_T count = 0;
    return size <= sizeof(buffer) && ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(address),
        buffer, size, &count) && count == size && memcmp(buffer, expected, size) == 0;
}
// Each call displacement lies inside a single aligned 8-byte word. Preserve
// surrounding instructions and atomically replace the word, never torn rel32.
static bool ReplaceDisplacement(uintptr_t address, LONG oldValue, LONG newValue) {
    auto aligned = address & ~uintptr_t(7); auto shift = (address - aligned) * 8;
    if (shift > 32) return false;
    LONG64 before = 0;
    if (!Read(aligned, before)) return false;
    auto bits = static_cast<uint64_t>(before);
    if (static_cast<LONG>((bits >> shift) & 0xFFFFFFFFULL) != oldValue) return false;
    auto after = static_cast<LONG64>((bits & ~(0xFFFFFFFFULL << shift)) |
        (static_cast<uint64_t>(static_cast<DWORD>(newValue)) << shift));
    DWORD protection = 0;
    if (!VirtualProtect(reinterpret_cast<void*>(aligned), 8, PAGE_EXECUTE_READWRITE, &protection)) return false;
    bool replaced = InterlockedCompareExchange64(reinterpret_cast<volatile LONG64*>(aligned), after, before) == before;
    DWORD ignored = 0;
    VirtualProtect(reinterpret_cast<void*>(aligned), 8, protection, &ignored);
    if (replaced) FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(aligned), 8);
    return replaced;
}
static bool Init() {
    if (attempted) return ready;
    attempted = true;
    uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    IMAGE_DOS_HEADER dos = {}; IMAGE_NT_HEADERS64 pe = {};
    if (!Read(base, dos) || dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew <= 0 ||
        dos.e_lfanew > 0x100000 || !Read(base + dos.e_lfanew, pe) || pe.Signature != IMAGE_NT_SIGNATURE ||
        pe.FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 || pe.FileHeader.TimeDateStamp != 0x697C2BF3 ||
        pe.OptionalHeader.SizeOfImage != 0x5E64000) {
        Log("interaction filter unavailable: unsupported game executable"); return false;
    }
    const unsigned char call1[] = {0xE8,0x52,0x15,0x04,0x00,0x83,0xF8,0x01,0x0F,0x85};
    const unsigned char call2[] = {0xE8,0x80,0x5B,0x01,0x00,0x83,0xF8,0x01,0x0F,0x85};
    const unsigned char overlapCode[] = {0x48,0x89,0x5C,0x24,0x10,0x56,0x48,0x83,0xEC,0x20,0x48,0x8B,0xF2,0x48,0x8B,0xD9};
    const unsigned char getterCode[] = {0x4C,0x8B,0xDC,0x48,0x81,0xEC,0x88,0x00,0x00,0x00,0x48,0x8B};
    const unsigned char interfaceCode[] = {0x40,0x53,0x41,0x54,0x41,0x55,0x41,0x56,0x48,0x83,0xEC,0x58};
    const uintptr_t getters[] = {0x1376E00,0x12AF720,0x12B0B10,0x13607F0};
    if (!Bytes(base+0x2EBDFB9, call1, sizeof(call1)) || !Bytes(base+0x2EE998B, call2, sizeof(call2)) ||
        !Bytes(base+0x2EFF510, overlapCode, sizeof(overlapCode)) ||
        !Bytes(base+0x17B70A0, interfaceCode, sizeof(interfaceCode))) {
        Log("interaction filter unavailable: overlap signature mismatch"); return false;
    }
    for (uintptr_t getter : getters) if (!Bytes(base+getter, getterCode, sizeof(getterCode))) {
        Log("interaction filter unavailable: class signature mismatch"); return false;
    }
    for (size_t i = 0; i < 3; ++i) allowedClasses[i] = reinterpret_cast<ClassGetter>(base+getters[i])();
    allowedInterface = reinterpret_cast<ClassGetter>(base+getters[3])();
    for (void* klass : allowedClasses) if (!klass) return false;
    if (!allowedInterface) return false;
    original = reinterpret_cast<Overlap>(base+0x2EFF510);
    interfaceLookup = reinterpret_cast<InterfaceLookup>(base+0x17B70A0);
    for (uintptr_t distance = 0x10000; !relay && distance <= 0x50000000; distance += 0x10000) {
        for (int sign : {1, -1}) {
            uintptr_t address = sign > 0 ? base+distance : (base > distance ? base-distance : 0);
            if (address) relay = VirtualAlloc(reinterpret_cast<void*>(address), 64, MEM_RESERVE|MEM_COMMIT, PAGE_READWRITE);
            if (relay) break;
        }
    }
    if (!relay) { Log("interaction filter unavailable: near relay allocation failed"); return false; }
    unsigned char jump[14] = {0xFF,0x25,0,0,0,0}; auto destination = &Filter;
    memcpy(jump+6, &destination, sizeof(destination)); memcpy(relay, jump, sizeof(jump));
    DWORD previous = 0;
    if (!VirtualProtect(relay, 64, PAGE_EXECUTE_READ, &previous)) return false;
    FlushInstructionCache(GetCurrentProcess(), relay, sizeof(jump));
    auto delta1 = static_cast<int64_t>(reinterpret_cast<uintptr_t>(relay)) - static_cast<int64_t>(base+0x2EBDFBE);
    auto delta2 = static_cast<int64_t>(reinterpret_cast<uintptr_t>(relay)) - static_cast<int64_t>(base+0x2EE9990);
    if (delta1 < INT32_MIN || delta1 > INT32_MAX || delta2 < INT32_MIN || delta2 > INT32_MAX) return false;
    LONG rel1 = static_cast<LONG>(delta1), rel2 = static_cast<LONG>(delta2);
    if (!ReplaceDisplacement(base+0x2EBDFBA, 0x41552, rel1)) return false;
    if (!ReplaceDisplacement(base+0x2EE998C, 0x15B80, rel2)) {
        if (!ReplaceDisplacement(base+0x2EBDFBA, rel1, 0x41552)) Log("interaction filter: partial hook rollback failed");
        return false;
    }
    ready = true; Log("interaction sphere filter ready (v1.24.32)"); return true;
}
static void Receipt() {
    FILE* file = nullptr;
    if (_wfopen_s(&file, DataPath(L"interact_filter.txt").c_str(), L"wb") == 0 && file) {
        fprintf(file, "%d|%llx", ready ? 1 : 0, static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(Load(&sphere))));
        fclose(file);
    }
}
} // namespace InteractionFilter
extern "C" __declspec(dllexport) int wsmod_interact_sphere(void* lua) {
    if (!RuntimeOwnsLua(lua)) return 0;
    using namespace InteractionFilter;
    Init(); auto request = ReadSmallFile(L"interact_sphere.txt");
    unsigned long long component = 0, owner = 0;
    if (request.compare(0, 6, L"query|") == 0) {
        if (swscanf_s(request.c_str()+6, L"%llx", &owner) != 1 ||
            Load(&hero) != reinterpret_cast<void*>(static_cast<uintptr_t>(owner)) ||
            !ValidSphere(Load(&sphere), Load(&hero), Load(&sphereClass))) Clear();
    } else {
        Clear();
        if (ready && swscanf_s(request.c_str(), L"%llx|%llx", &component, &owner) == 2) {
            void* candidate = reinterpret_cast<void*>(static_cast<uintptr_t>(component));
            void* actor = reinterpret_cast<void*>(static_cast<uintptr_t>(owner)); void* klass = nullptr;
            if (Read(static_cast<uintptr_t>(component)+0x10, klass) && ValidSphere(candidate, actor, klass)) {
                InterlockedExchangePointer(&hero, actor); InterlockedExchangePointer(&sphereClass, klass);
                InterlockedExchangePointer(&sphere, candidate);
            }
        }
    }
    Receipt(); return 0;
}
