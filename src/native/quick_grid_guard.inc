// AI range evaluation needs a source grid. Both v1.24.32 paths already handle
// a missing ability lookup by returning no result, before generating any grids.
// Return that same result if the game's preceding grid lookup returned null.
namespace QuickGridGuard {
constexpr uintptr_t kAbilityLookup = 0x8D6190;
constexpr size_t kReservation = 0x10000;
constexpr size_t kRelaySize = 12;

// Include the grid lookup, saved-grid register, ability lookup and native null branch.
constexpr unsigned char kScorePath[] = {
    0x48,0x8B,0xCF,0xE8,0x1D,0x1C,0x00,0x00,0x4C,0x8B,0xE8,0x4D,0x8B,0xF4,
    0x48,0x8B,0x8F,0xB8,0x03,0x00,0x00,0x48,0x81,0xC1,0x10,0x05,0x00,0x00,
    0x48,0x8B,0x11,0xFF,0x52,0x10,0x48,0x8B,0xC8,0x8B,0x97,0x84,0x03,0x00,0x00,
    0xE8,0xA5,0xA6,0x92,0xFF,0x48,0x8B,0xF0,0x48,0x85,0xC0,0x0F,0x84,0xBB,0x03,0x00,0x00
};
constexpr unsigned char kTargetPath[] = {
    0x48,0x8B,0xCF,0xE8,0x03,0x50,0xFF,0xFF,0x4C,0x8B,0xF8,
    0x48,0x8B,0x8F,0xB8,0x03,0x00,0x00,0x48,0x81,0xC1,0x10,0x05,0x00,0x00,
    0x48,0x8B,0x11,0xFF,0x52,0x10,0x48,0x8B,0xC8,0x8B,0x97,0x84,0x03,0x00,0x00,
    0xE8,0x8E,0xDA,0x91,0xFF,0x48,0x8B,0xF0,0x48,0x85,0xC0,0x0F,0x84,0x72,0x01,0x00,0x00
};
constexpr unsigned char kScoreExit[] = {0x49,0x8B,0xC6,0x48,0x81,0xC4,0x28,0x02,0x00,0x00};
constexpr unsigned char kTargetExit[] = {0x32,0xC0,0x48,0x8B,0x5C,0x24,0x70};
constexpr unsigned char kLookupEntry[] = {0x48,0x8B,0x81,0xF8,0x04,0x00,0x00,0x48,0x63,0x89,0x00,0x05,0x00,0x00};
constexpr unsigned char kGridEntry[] = {0x48,0x83,0xEC,0x38,0x48,0x8B,0x81,0x50,0x02,0x00,0x00};

struct Site { uintptr_t lookupCall; unsigned char gridTest; };
constexpr Site kScore = {0xFABAE6, 0xED};  // test r13, r13
constexpr Site kTarget = {0xFB86FD, 0xFF}; // test r15, r15

struct Edit { uintptr_t word; LONG64 before, after; };

static bool Rel32(uintptr_t from, uintptr_t to, int32_t& out) {
    auto delta = static_cast<int64_t>(to) - static_cast<int64_t>(from);
    if (delta < INT32_MIN || delta > INT32_MAX) return false;
    out = static_cast<int32_t>(delta);
    return true;
}

// Both CALL displacements straddle aligned words. Pick an entry with the same
// low address bits as the native callee, so only the high bytes need to change.
// This leaves just one naturally aligned, atomic compare/exchange per site.
constexpr unsigned LowBytes(uintptr_t call) { return 8 - ((call + 1) & 7); }
constexpr uint32_t LowMask(uintptr_t call) { return (uint32_t{1} << (8 * LowBytes(call))) - 1; }
static_assert(LowBytes(kScore.lookupCall) == 1 && LowBytes(kTarget.lookupCall) == 2);

static bool Prepare(uintptr_t call, uintptr_t native, uintptr_t relay, Edit& edit) {
    unsigned low = LowBytes(call);
    if (low >= sizeof(int32_t)) return false;
    int32_t oldRel = 0, newRel = 0;
    if (!Rel32(call + 5, native, oldRel) || !Rel32(call + 5, relay, newRel)) return false;
    uint32_t oldBits = static_cast<uint32_t>(oldRel), newBits = static_cast<uint32_t>(newRel);
    if (((oldBits ^ newBits) & LowMask(call)) != 0) return false;
    unsigned char original[5] = {};
    if (!InteractionFilter::Read(call, original) || original[0] != 0xE8 || memcmp(original + 1, &oldRel, sizeof(oldRel))) return false;
    edit.word = call + 1 + low;
    if (!InteractionFilter::Read(edit.word, edit.before)) return false;
    unsigned shift = 8 * low;
    uint64_t mask = UINT32_MAX >> shift, before = static_cast<uint64_t>(edit.before);
    if ((before & mask) != (oldBits >> shift)) return false;
    edit.after = static_cast<LONG64>((before & ~mask) | (newBits >> shift));
    return true;
}

static bool Swap(const Edit& edit, bool undo = false) {
    auto* word = reinterpret_cast<volatile LONG64*>(edit.word);
    DWORD old = 0, unused = 0;
    auto* address = reinterpret_cast<void*>(edit.word);
    if (!VirtualProtect(address, sizeof(*word), PAGE_EXECUTE_READWRITE, &old)) return false;
    LONG64 from = undo ? edit.after : edit.before, to = undo ? edit.before : edit.after;
    bool swapped = InterlockedCompareExchange64(word, to, from) == from;
    if (!VirtualProtect(address, sizeof(*word), old, &unused)) Log("quick grid guard: failed to restore code protection");
    if (swapped) FlushInstructionCache(GetCurrentProcess(), address, sizeof(*word));
    return swapped;
}

static bool WriteRelay(unsigned char* out, uintptr_t native, unsigned char gridTest) {
    // A true leaf at the original call boundary: no stack frame or nonvolatile
    // writes. With a grid, tail-call the original with its arguments untouched.
    unsigned char code[kRelaySize] = {0x4D,0x85,gridTest,0x0F,0x85,0,0,0,0,0x31,0xC0,0xC3};
    int32_t branch = 0;
    if (!Rel32(reinterpret_cast<uintptr_t>(out + 9), native, branch)) return false;
    memcpy(code + 5, &branch, sizeof(branch));
    memcpy(out, code, sizeof(code));
    return true;
}

// The game already uses this build check for its interaction filter. Checking
// the instruction bytes as well avoids patching a changed or already-hooked site.
static bool Supported(uintptr_t base) {
    IMAGE_DOS_HEADER dos = {}; IMAGE_NT_HEADERS64 pe = {};
    return InteractionFilter::Read(base, dos) && dos.e_magic == IMAGE_DOS_SIGNATURE && dos.e_lfanew > 0 && dos.e_lfanew <= 0x100000 &&
        InteractionFilter::Read(base + dos.e_lfanew, pe) && pe.Signature == IMAGE_NT_SIGNATURE &&
        pe.FileHeader.Machine == IMAGE_FILE_MACHINE_AMD64 && pe.FileHeader.TimeDateStamp == 0x697C2BF3 &&
        pe.OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC && pe.OptionalHeader.SizeOfImage == 0x5E64000;
}

template<size_t N> static bool Matches(uintptr_t address, const unsigned char (&expected)[N]) {
    unsigned char bytes[N];
    return InteractionFilter::Read(address, bytes) && memcmp(bytes, expected, N) == 0;
}

static void Init() {
    static bool attempted = false;
    if (attempted) return;
    attempted = true;
    auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (!Supported(base)) { Log("quick grid guard unavailable: unsupported game executable"); return; }
    if (!Matches(base + 0xFABABB, kScorePath) || !Matches(base + 0xFB86D5, kTargetPath) ||
        !Matches(base + 0xFABEB2, kScoreExit) || !Matches(base + 0xFB8880, kTargetExit) ||
        !Matches(base + kAbilityLookup, kLookupEntry) || !Matches(base + 0xFAD6E0, kGridEntry)) {
        Log("quick grid guard unavailable: AI range signature mismatch"); return;
    }
    auto target = base + kAbilityLookup;
    auto scoreOffset = target & LowMask(kScore.lookupCall), targetOffset = target & LowMask(kTarget.lookupCall);
    SYSTEM_INFO info = {};
    GetSystemInfo(&info);
    if (info.dwAllocationGranularity != kReservation || scoreOffset + kRelaySize > targetOffset ||
        targetOffset + kRelaySize > kReservation) {
        Log("quick grid guard unavailable: unsupported relay layout"); return;
    }
    unsigned char* block = nullptr;
    for (uintptr_t delta = 0x06000000; delta < 0x20000000 && !block; delta += kReservation) {
        auto candidate = (base + delta) & ~uintptr_t(kReservation - 1);
        block = static_cast<unsigned char*>(VirtualAlloc(reinterpret_cast<void*>(candidate), targetOffset + kRelaySize,
            MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    }
    if (!block) { Log("quick grid guard unavailable: near relay allocation failed"); return; }
    auto* scoreRelay = block + scoreOffset;
    auto* targetRelay = block + targetOffset;
    Edit score = {}, aim = {};
    DWORD previous = 0;
    if (!WriteRelay(scoreRelay, target, kScore.gridTest) || !WriteRelay(targetRelay, target, kTarget.gridTest) ||
        !Prepare(base + kScore.lookupCall, target, reinterpret_cast<uintptr_t>(scoreRelay), score) ||
        !Prepare(base + kTarget.lookupCall, target, reinterpret_cast<uintptr_t>(targetRelay), aim) ||
        !VirtualProtect(block, targetOffset + kRelaySize, PAGE_EXECUTE_READ, &previous) ||
        !FlushInstructionCache(GetCurrentProcess(), block, targetOffset + kRelaySize) || !Swap(score)) {
        VirtualFree(block, 0, MEM_RELEASE);
        Log("quick grid guard unavailable: AI range relay setup failed"); return;
    }
    // Keep the relay for the process lifetime once published. It does not call
    // back into the DLL, so mod reload cannot invalidate it.
    if (!Swap(aim)) {
        bool restored = Swap(score, true);
        Log(restored ? "quick grid guard unavailable: second callsite changed" : "quick grid guard: partial install; first callsite could not be restored");
        return;
    }
    Log("quick grid guard ready (two AI range paths, v1.24.32)");
}
} // namespace QuickGridGuard

extern "C" __declspec(dllexport) int wsmod_quick_grid_guard(void* lua) {
    if (RuntimeOwnsLua(lua)) QuickGridGuard::Init();
    return 0;
}
