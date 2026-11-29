// v1.24.32: scoped timer save. Include after RuntimeOwnsLua() and Log().
// Only private copies bypass the viewport screenshot and redirect serialization. The game's
// native request checks, slot rotation, NPC snapshot, and save data construction remain in use.
namespace FixedTimerSave {
namespace {

constexpr int Requested = 1, Busy = 2, Retry = 3; // number of existing Lua arguments to return
constexpr DWORD FirstSlot = 30, LastSlot = 59;
constexpr DWORD ImageStamp = 0x697C2BF3, ImageSize = 0x5E64000;
constexpr DWORD ManagerRva = 0x0F8A400, AutoRva = 0x12436A0, RequestRva = 0x1264830;
constexpr DWORD CompleteRva = 0x125EB40, NpcSnapshotRva = 0x1224480;
constexpr DWORD SaveToMemoryRva = 0x3030840, FreeRva = 0x1443CD0, CompressRva = 0x52CF40;
constexpr DWORD NotifyRva = 0x1243C10;
constexpr DWORD PathObjectRva = 0x545A600, PathVtableRva = 0x42939B0, SavePathRva = 0x12363D0;
constexpr DWORD SaveConfigRva = 0x174D030, ConfigFileRva = 0x576C948;
constexpr DWORD RequestOffset = 0x900;
constexpr DWORD StageThunk = 0xB00, CommitThunk = 0xB10, UnwindAt = 0xB20;
constexpr DWORD RegionSize = 0x1000;

// The layouts below are taken from the verified request/completion routines, not from UE guesses.
constexpr size_t IndexAt = 0x30, ConfigAt = 0x38, NotifyThisAt = 0x70;
constexpr size_t PendingAt = 0x88, OtherPendingAt = 0x90, PendingSlotAt = 0x98, ConfigEntriesAt = 0x28;
struct NativeArray { void* data; int32_t num, max; };
struct SlotMeta { unsigned char bytes[0x48]; };
static_assert(sizeof(NativeArray) == 0x10 && sizeof(wchar_t) == 2, "Win64 game ABI");

struct FileStage {
    wchar_t target[MAX_PATH], temp[MAX_PATH];
    NativeArray bytes;
    HANDLE worker;
    DWORD error;
    bool created, ready, fatal;
};
struct Attempt {
    uintptr_t manager, config;
    SlotMeta* entry;
    SlotMeta prior;
    FileStage file[2]; // slot first, then JHSaveConfig
    unsigned stages;
    DWORD slot, error, priorPendingSlot;
    bool requestStarted, detached, published, fatal;
};

static uintptr_t image = 0;
static BYTE* clones = nullptr;
static RUNTIME_FUNCTION unwind[2] = {};
static bool initialized = false, disabled = false;
static volatile LONG inUse = 0, serial = 0;
static thread_local Attempt* active = nullptr;

template<class Fn> static Fn Native(DWORD rva) { return reinterpret_cast<Fn>(image + rva); }
template<class T> static bool Read(uintptr_t address, T& out) {
    SIZE_T got = 0;
    return address && address <= UINTPTR_MAX - sizeof(out) &&
        ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(address), &out, sizeof(out), &got) &&
        got == sizeof(out);
}
template<class T> static T& Field(uintptr_t self, size_t offset) {
    return *reinterpret_cast<T*>(self + offset);
}

static void FreeNative(void* p) {
    if (p) Native<void (*)(void*)>(FreeRva)(p);
}
static void FreeMeta(const SlotMeta& entry) {
    for (const size_t offset : {size_t(0x08), size_t(0x18), size_t(0x30)}) {
        void* p = nullptr;
        memcpy(&p, entry.bytes + offset, sizeof(p));
        FreeNative(p);
    }
}

static bool PathFor(wchar_t (&target)[MAX_PATH], const wchar_t* name) {
    uintptr_t vt = 0, method = 0, sibling = 0;
    if (!Read(image + PathObjectRva, vt) || vt != image + PathVtableRva ||
        !Read(vt + 0x30, method) || method != image + SavePathRva ||
        !Read(vt + 0x18, sibling) || sibling != image + 0x1236230) return false;
    NativeArray result{};
    Native<void (*)(void*, NativeArray*, const wchar_t*, int)>(SavePathRva)(
        reinterpret_cast<void*>(image + PathObjectRva), &result, name, 0);
    const int n = result.num;
    SIZE_T read = 0;
    const bool copied = result.data && n > 4 && n <= MAX_PATH && result.max >= n &&
        ReadProcessMemory(GetCurrentProcess(), result.data, target, size_t(n) * sizeof(wchar_t), &read) &&
        read == size_t(n) * sizeof(wchar_t) && target[n - 1] == L'\0' && wcslen(target) == size_t(n - 1);
    FreeNative(result.data);
    if (!copied) return false;
    for (int i = 0; i < n; ++i) if (target[i] == L'/') target[i] = L'\\';
    if (target[1] != L':' || target[2] != L'\\') return false;
    wchar_t normalized[MAX_PATH], suffix[40];
    if (swprintf_s(suffix, L"\\SaveGames\\%ls.sav", name) < 0) return false;
    const size_t length = wcslen(target), tail = wcslen(suffix);
    const DWORD full = GetFullPathNameW(target, MAX_PATH, normalized, nullptr);
    return length > tail && _wcsicmp(target + length - tail, suffix) == 0 && full == length &&
        wcscmp(target, normalized) == 0;
}

static DWORD Compress(const NativeArray& bytes, BYTE* buffer, uint32_t& length, bool& fatal) {
    __try {
        const int result = Native<int (*)(void*, uint32_t*, const void*, uint32_t, int)>(CompressRva)(
            buffer, &length, bytes.data, uint32_t(bytes.num), 1);
        return result == 0 ? ERROR_SUCCESS : ERROR_INVALID_DATA;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        fatal = true;
        return GetExceptionCode();
    }
}

static DWORD WINAPI WriteStage(void* parameter) {
    auto& file = *static_cast<FileStage*>(parameter);
    const uint32_t length = uint32_t(file.bytes.num);
    const uint32_t capacity = length + (length >> 25) + (length >> 14) + (length >> 12) + 13;
    constexpr DWORD HeaderSize = 3 * sizeof(uint32_t);
    auto* buffer = static_cast<BYTE*>(HeapAlloc(GetProcessHeap(), 0, capacity + HeaderSize));
    if (!buffer) { file.error = ERROR_NOT_ENOUGH_MEMORY; return 0; }
    uint32_t compressed = capacity;
    file.error = Compress(file.bytes, buffer + HeaderSize, compressed, file.fatal);
    if (!file.error && (!compressed || compressed > capacity)) file.error = ERROR_INVALID_DATA;
    if (!file.error) {
        const uint32_t header[] = {14, length, compressed}; // game save container, then zlib stream of GVAS
        memcpy(buffer, header, sizeof(header));
        const HANDLE out = CreateFileW(file.temp, GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (out == INVALID_HANDLE_VALUE) file.error = GetLastError();
        else {
            file.created = true;
            const DWORD size = compressed + HeaderSize;
            DWORD written = 0;
            if (!WriteFile(out, buffer, size, &written, nullptr)) file.error = GetLastError();
            else if (written != size) file.error = ERROR_WRITE_FAULT;
            else if (!FlushFileBuffers(out)) file.error = GetLastError();
            if (!CloseHandle(out) && !file.error) file.error = GetLastError();
        }
    }
    HeapFree(GetProcessHeap(), 0, buffer);
    file.ready = file.created && !file.error;
    return 0;
}

static void JoinStage(Attempt& a, FileStage& file) {
    if (file.worker) {
        // The worker only compresses and writes; Unreal allocations are freed on the game thread.
        WaitForSingleObject(file.worker, INFINITE);
        CloseHandle(file.worker);
        file.worker = nullptr;
    }
    if (file.error && !a.error) a.error = file.error;
    if (file.fatal) a.fatal = true;
}

static bool NameMatches(const NativeArray* supplied, const wchar_t* expected) {
    NativeArray text{};
    if (!Read(reinterpret_cast<uintptr_t>(supplied), text) || !text.data || text.max < text.num) return false;
    const size_t count = wcslen(expected) + 1;
    wchar_t name[24]{};
    SIZE_T read = 0;
    return count <= _countof(name) && text.num == int(count) &&
        ReadProcessMemory(GetCurrentProcess(), text.data, name, count * sizeof(wchar_t), &read) &&
        read == count * sizeof(wchar_t) && memcmp(name, expected, read) == 0;
}

static bool Stage(uintptr_t manager, uintptr_t object, const NativeArray* name, int user) {
    Attempt& a = *active;
    const unsigned index = a.stages++;
    if (a.error) return false;
    wchar_t slot[8];
    swprintf_s(slot, L"%lu", a.slot);
    if (index >= _countof(a.file) || manager != a.manager || user != 0 || !object ||
        (object == a.config) != (index == 1) || !NameMatches(name, index == 0 ? slot : L"JHSaveConfig")) {
        a.error = ERROR_INVALID_DATA;
        return false;
    }
    FileStage& file = a.file[index];
    uint32_t tag = 0;
    if (!Native<bool (*)(uintptr_t, NativeArray*)>(SaveToMemoryRva)(object, &file.bytes) ||
        file.bytes.num < 12 || file.bytes.num > 0x08000000 || file.bytes.max < file.bytes.num ||
        !Read(reinterpret_cast<uintptr_t>(file.bytes.data), tag) || tag != 0x53415647) { // GVAS
        a.error = ERROR_INVALID_DATA;
        return false;
    }
    file.worker = CreateThread(nullptr, 0, WriteStage, &file, 0, nullptr);
    if (!file.worker) WriteStage(&file);
    return false; // original completion ignores both return values; only Commit publishes
}

static DWORD ExistingFile(const wchar_t* path, bool& exists) {
    const DWORD attrs = GetFileAttributesW(path);
    exists = attrs != INVALID_FILE_ATTRIBUTES;
    if (!exists) {
        const DWORD error = GetLastError();
        return error == ERROR_FILE_NOT_FOUND ? ERROR_SUCCESS : error;
    }
    return attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT) ? ERROR_INVALID_DATA : ERROR_SUCCESS;
}

constexpr DWORD ReplaceSaveFile = MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH;

static DWORD RestoreSlot(const wchar_t* target, const wchar_t* backup) {
    // A scanner can open either file just after the rename. Wait only on the rollback path.
    constexpr DWORD RetryMs[] = {10, 20, 40, 80};
    for (unsigned retry = 0;; ++retry) {
        if (backup ? MoveFileExW(backup, target, ReplaceSaveFile) : DeleteFileW(target)) return ERROR_SUCCESS;
        const DWORD error = GetLastError();
        if (!backup && error == ERROR_FILE_NOT_FOUND) return ERROR_SUCCESS;
        if (retry == _countof(RetryMs) ||
            (error != ERROR_SHARING_VIOLATION && error != ERROR_LOCK_VIOLATION && error != ERROR_ACCESS_DENIED))
            return error;
        Sleep(RetryMs[retry]);
    }
}

static bool Publish(Attempt& a) {
    auto& slot = a.file[0];
    auto& config = a.file[1];
    JoinStage(a, slot);
    JoinStage(a, config);
    if (a.error) return false;
    if (a.stages != _countof(a.file) || !slot.ready || !config.ready) {
        a.error = ERROR_INVALID_DATA;
        return false;
    }

    bool prior = false, configExists = false;
    a.error = ExistingFile(slot.target, prior);
    if (!a.error) a.error = ExistingFile(config.target, configExists);
    if (a.error) return false;
    wchar_t backup[MAX_PATH];
    if (swprintf_s(backup, L"%ls.old", slot.temp) < 0) { a.error = ERROR_FILENAME_EXCED_RANGE; return false; }
    if (prior && !CreateHardLinkW(backup, slot.target, nullptr) && !CopyFileW(slot.target, backup, TRUE)) {
        a.error = GetLastError();
        return false;
    }
    if (!MoveFileExW(slot.temp, slot.target, prior ? ReplaceSaveFile : MOVEFILE_WRITE_THROUGH)) {
        a.error = GetLastError();
        if (prior) DeleteFileW(backup);
        return false;
    }
    slot.created = false;
    if (!MoveFileExW(config.temp, config.target, configExists ? ReplaceSaveFile : MOVEFILE_WRITE_THROUGH)) {
        a.error = GetLastError();
        const DWORD rollbackError = RestoreSlot(slot.target, prior ? backup : nullptr);
        if (rollbackError) {
            a.fatal = true;
            if (prior) Log("timer save: rollback failed (%lu); prior file: %ls", rollbackError, backup);
            else Log("timer save: rollback could not remove new slot (%lu)", rollbackError);
        }
        return false;
    }
    config.created = false;
    if (prior) DeleteFileW(backup);
    return true;
}

static void Commit(uintptr_t delegateList, const SlotMeta* entry, DWORD slot) {
    Attempt& a = *active;
    if (delegateList != a.manager + NotifyThisAt || entry != a.entry || slot != a.slot || a.published) {
        a.error = ERROR_INVALID_DATA;
        return;
    }
    a.published = Publish(a);
    if (!a.published) return;
    Field<DWORD>(a.manager, IndexAt) = slot < LastSlot ? slot + 1 : FirstSlot;
    Native<void (*)(uintptr_t, const SlotMeta*, DWORD)>(NotifyRva)(delegateList, entry, slot);
}

// Signed entries record disp32 offsets; negative means one immediate byte follows the disp32.
// These are the old DLL's completion relocations and the verified SaveSlot request relocations.
constexpr int16_t CompleteRelocs[] = {
    -0x37, 0x41, 0x53, 0x5C, 0x7B, 0x80, 0x88, 0x95, 0xF1, 0x127, 0x141, 0x156,
    0x163, 0x185, 0x1C2, 0x1D1, 0x1E0, 0x1F9, 0x20D, 0x23C, 0x24B, 0x250, 0x25F, 0x26C,
    0x27B, 0x285, 0x2E6, 0x2F0, 0x2F8, 0x303, 0x310, 0x339, 0x33E, 0x349, 0x34E, 0x359,
    0x35E, 0x369, 0x36E, 0x379, 0x37E, 0x389, 0x38E, 0x399, 0x39E, 0x3A9, 0x3AE, 0x3B9,
    0x3BE, 0x3C9, 0x3CE, 0x3D9, 0x3DE, 0x3E9, 0x3EE, 0x3F9, 0x3FE, 0x409, 0x40E, 0x419,
    0x41E, 0x430, 0x444, 0x473, 0x47F, 0x48F, 0x4B2, 0x4B7, 0x4BF, 0x4C4, 0x4D0, 0x4D5,
    0x4E1, 0x4E6, 0x4F2, 0x4F7, 0x504, 0x53C, 0x541, 0x560, 0x570, 0x59A, 0x5D9, 0x5DF,
    0x5E7, 0x5F9, 0x602, 0x608, -0x631, 0x63B, 0x64D, 0x656, 0x670, -0x676, 0x684, 0x696,
    0x69F, -0x6AA, 0x6B4, 0x6C6, 0x6CF, 0x708, 0x71F, -0x725, 0x72F, 0x741, 0x74A, 0x759,
    0x765, 0x7A1, 0x7B4, 0x7CE, 0x7DE, 0x7F1, 0x7FB, 0x807, 0x81A, 0x82D, 0x832, 0x864, 0x873,
};
constexpr int16_t RequestRelocs[] = {
    0x24, 0x31, 0x66, 0x6D, 0x74, 0x7E, 0x86, 0x8E, 0x99, 0xA6, 0xD7, 0xE1, 0xE8, 0xF7,
    0xFC, 0x10D, 0x120, 0x12A, 0x140, 0x157, 0x165, 0x17C, 0x183, 0x18A, 0x194, 0x19C, 0x1A4,
    0x1AF, 0x1BD, 0x1CF,
};

static uint32_t Crc(const BYTE* bytes, size_t size) {
    uint32_t crc = 0xffffffff;
    for (size_t i = 0; i < size; ++i) {
        crc ^= bytes[i];
        for (unsigned bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ ((0u - (crc & 1)) & 0xedb88320u);
    }
    return ~crc;
}

static bool Rel32(BYTE* destination, uintptr_t next, uintptr_t target) {
    const int64_t delta = int64_t(target) - int64_t(next);
    if (delta < INT32_MIN || delta > INT32_MAX) return false;
    const int32_t displacement = int32_t(delta);
    memcpy(destination, &displacement, sizeof(displacement));
    return true;
}

template<size_t N> static bool Clone(BYTE* allocation, DWORD offset, DWORD source, DWORD size,
        const int16_t (&relocs)[N], RUNTIME_FUNCTION& function) {
    DWORD64 foundBase = 0;
    const auto* original = RtlLookupFunctionEntry(image + source, &foundBase, nullptr);
    if (!original || foundBase != image || original->BeginAddress != source || original->EndAddress - source != size)
        return false;
    auto* code = allocation + offset;
    const auto* from = reinterpret_cast<const BYTE*>(image + source);
    memcpy(code, from, size);
    for (const int16_t r : relocs) {
        const unsigned field = r < 0 ? unsigned(-r) : unsigned(r), tail = r < 0 ? 5 : 4;
        if (field + tail > size) return false;
        int32_t before = 0;
        memcpy(&before, from + field, sizeof(before));
        const uintptr_t target = uintptr_t(from + field + tail) + before;
        if (target < image || target - image >= ImageSize ||
            !Rel32(code + field, uintptr_t(code + field + tail), target)) return false;
    }
    // Copy only the stack-unwind codes. The original C++ EH IP maps refer to the game's addresses,
    // not this allocation. A fault crossing either copy is handled by the outer SEH guard.
    const DWORD unwindOffset = UnwindAt + (offset ? 0x40 : 0);
    const auto* info = reinterpret_cast<const BYTE*>(image + original->UnwindData);
    const unsigned unwindSize = 4 + 2 * ((unsigned(info[2]) + 1) & ~1u);
    if (info[0] != 0x11 || unwindSize > 0x40) return false;
    memcpy(allocation + unwindOffset, info, unwindSize);
    allocation[unwindOffset] = 1;
    function = {offset, offset + size, unwindOffset};
    return true;
}

static void AbsoluteJump(BYTE* at, uintptr_t target) {
    constexpr BYTE indirect[] = {0xff, 0x25, 0, 0, 0, 0}; // jmp [rip+0], then absolute address
    memcpy(at, indirect, sizeof(indirect));
    memcpy(at + sizeof(indirect), &target, sizeof(target));
}

static bool Initialize() {
    if (initialized) return clones != nullptr;
    initialized = true;
    image = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    IMAGE_DOS_HEADER dos{};
    IMAGE_NT_HEADERS64 nt{};
    if (!Read(image, dos) || dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew <= 0 || dos.e_lfanew > 0x1000 ||
        !Read(image + dos.e_lfanew, nt) || nt.Signature != IMAGE_NT_SIGNATURE ||
        nt.FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 || nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
        nt.FileHeader.TimeDateStamp != ImageStamp || nt.OptionalHeader.SizeOfImage != ImageSize) return false;

    constexpr struct { DWORD rva, size, crc; } checks[] = {
        {ManagerRva, 0xfc, 0x6C073C29}, {AutoRva, 0xc8, 0xA34415C7}, {RequestRva, 0x1e9, 0x810AE38F},
        {CompleteRva, 0x89b, 0xE8BD666D}, {NpcSnapshotRva, 0x566, 0xD0325652}, {0x0FEDA40, 0x48e, 0xB7E122D8},
        {SaveToMemoryRva, 0x1d7, 0x209CDA4A}, {FreeRva, 0x34, 0x89D43A08}, {CompressRva, 0xbe, 0x17CD6AF1},
        {NotifyRva, 0xc7, 0xA95A8A14}, {SaveConfigRva, 0x20, 0xC0B65E65}, {0x1268370, 0x20, 0xE152BCAE},
        {0x1236230, 0x9b, 0x73A6DFED}, {SavePathRva, 0x434, 0x678EF996},
    };
    for (const auto& check : checks)
        if (Crc(reinterpret_cast<const BYTE*>(image + check.rva), check.size) != check.crc) return false;

    BYTE* block = nullptr;
    for (uintptr_t delta = 0x18000000; delta < 0x48000000 && !block; delta += 0x10000)
        block = static_cast<BYTE*>(VirtualAlloc(reinterpret_cast<void*>((image + delta) & ~uintptr_t(0xffff)),
            RegionSize, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!block) return false;
    const bool copied = Clone(block, 0, CompleteRva, 0x89b, CompleteRelocs, unwind[0]) &&
        Clone(block, RequestOffset, RequestRva, 0x1e9, RequestRelocs, unwind[1]);
    if (copied) {
        AbsoluteJump(block + StageThunk, reinterpret_cast<uintptr_t>(&Stage));
        AbsoluteJump(block + CommitThunk, reinterpret_cast<uintptr_t>(&Commit));
        // Modifications are confined to the allocated copies. Use the native NPC snapshot unchanged.
        block[RequestOffset + 0xe5] = 0xeb; // from 0x1264915 to 0x1264967: skip binding and screenshot dispatch
        block[RequestOffset + 0xe6] = 0x50;
        block[0x62d] = 0xeb; // use supplied 120x80 preview; do not read the game's screenshot buffer
        block[0x84e] = 0xeb; // do not clear the game's screenshot buffer, either
        if (Rel32(block + 0x7f1, uintptr_t(block + 0x7f5), uintptr_t(block + StageThunk)) &&
            Rel32(block + 0x807, uintptr_t(block + 0x80b), uintptr_t(block + StageThunk)) &&
            Rel32(block + 0x81a, uintptr_t(block + 0x81e), uintptr_t(block + CommitThunk))) {
            DWORD old = 0;
            if (VirtualProtect(block, RegionSize, PAGE_EXECUTE_READ, &old) &&
                FlushInstructionCache(GetCurrentProcess(), block, RegionSize) &&
                RtlAddFunctionTable(unwind, _countof(unwind), reinterpret_cast<DWORD64>(block))) {
                clones = block;
                return true;
            }
        }
    }
    VirtualFree(block, 0, MEM_RELEASE);
    return false;
}

static void MakePreview(uint32_t (&pixels)[120 * 80]) {
    for (int y = 0; y < 80; ++y) for (int x = 0; x < 120; ++x) {
        const int dx = x - 90, dy = y - 23;
        uint32_t color = dx * dx + dy * dy <= 64 ? 0xffe9ce92 : 0xffa7beb3;
        if (y >= 25 + abs(x - 75) / 2) color = 0xff627e78;
        if (y >= 36 + abs(x - 27) / 3) color = 0xff365955;
        pixels[y * 120 + x] = color;
    }
}

static int Run(Attempt& a) {
    if (disabled) return Retry;
    if (!Initialize()) {
        disabled = true;
        Log("timer save disabled: unrecognized v1.24.32 save code or unavailable private copies");
        return Retry;
    }
    a.manager = Native<uintptr_t (*)()>(ManagerRva)();
    if (!a.manager) return Busy;
    auto manager = a.manager;
    if (Field<uintptr_t>(manager, PendingAt) || Field<uintptr_t>(manager, OtherPendingAt)) return Busy;
    a.slot = Field<DWORD>(manager, IndexAt);
    a.config = Field<uintptr_t>(manager, ConfigAt);
    NativeArray entries{};
    if (a.slot < FirstSlot || a.slot > LastSlot || !a.config ||
        !Read(a.config + ConfigEntriesAt, entries) || !entries.data || entries.num <= int(a.slot) || entries.max < entries.num)
        return Busy;
    const uintptr_t address = reinterpret_cast<uintptr_t>(entries.data) + a.slot * sizeof(SlotMeta);
    a.entry = reinterpret_cast<SlotMeta*>(address);

    wchar_t slotName[8];
    swprintf_s(slotName, L"%lu", a.slot);
    if (!PathFor(a.file[0].target, slotName) || !PathFor(a.file[1].target, L"JHSaveConfig")) {
        a.error = ERROR_INVALID_NAME;
        return Retry;
    }
    const wchar_t* slotLeaf = wcsrchr(a.file[0].target, L'\\');
    const wchar_t* configLeaf = wcsrchr(a.file[1].target, L'\\');
    if (slotLeaf - a.file[0].target != configLeaf - a.file[1].target ||
        _wcsnicmp(a.file[0].target, a.file[1].target, size_t(slotLeaf - a.file[0].target)) != 0) {
        a.error = ERROR_INVALID_NAME;
        return Retry;
    }
    const DWORD nonce = DWORD(InterlockedIncrement(&serial));
    for (auto& file : a.file) {
        if (_snwprintf_s(file.temp, _countof(file.temp), _TRUNCATE, L"%ls.ws-%lu-%llu-%lu.tmp", file.target,
                GetCurrentProcessId(), static_cast<unsigned long long>(GetTickCount64()), nonce) < 0 ||
            wcslen(file.temp) + 4 >= _countof(file.temp)) {
            a.error = ERROR_FILENAME_EXCED_RANGE;
            return Retry;
        }
    }

    const ULONGLONG started = GetTickCount64();
    const auto request = reinterpret_cast<bool (*)(uintptr_t, DWORD, bool, NativeArray*)>(clones + RequestOffset);
    NativeArray name{}; // native AutoSave also supplies an empty FString, which SaveSlot consumes
    a.priorPendingSlot = Field<DWORD>(manager, PendingSlotAt);
    a.requestStarted = true;
    if (!request(manager, a.slot, true, &name)) return Retry;
    if (Field<uintptr_t>(manager, PendingAt) || Field<uintptr_t>(manager, OtherPendingAt) ||
        Field<DWORD>(manager, PendingSlotAt) != a.slot || Field<uintptr_t>(manager, ConfigAt) != a.config ||
        !Read(a.config + ConfigEntriesAt, entries) || !entries.data || entries.num <= int(a.slot) || entries.max < entries.num ||
        reinterpret_cast<uintptr_t>(entries.data) + a.slot * sizeof(SlotMeta) != address || !Read(address, a.prior)) {
        a.error = ERROR_INVALID_DATA;
        return Retry;
    }
    uint32_t pixels[120 * 80];
    MakePreview(pixels);
    const NativeArray preview{pixels, _countof(pixels), _countof(pixels)};
    a.detached = true;
    memset(a.entry, 0, sizeof(*a.entry)); // original metadata stays intact in a.prior until both files are published
    reinterpret_cast<void (*)(uintptr_t, int, int, const NativeArray*)>(clones)(manager, 120, 80, &preview);
    if (!a.published) return Retry;
    // The original AutoSave persists the next slot in the manager's .ini after rotation.
    Native<void (*)(uintptr_t, DWORD, const wchar_t*, uintptr_t, bool)>(SaveConfigRva)(
        manager, 0x4000, nullptr, Field<uintptr_t>(image, ConfigFileRva), true);
    Log("timer save: slot=%lu fixed preview, native NPC snapshot, total=%llums", a.slot,
        static_cast<unsigned long long>(GetTickCount64() - started));
    return Requested;
}

static int RunGuarded(Attempt& a) {
    __try { return Run(a); }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        a.error = GetExceptionCode();
        a.fatal = true;
        return a.published ? Requested : Retry;
    }
}

static void RestoreGameState(Attempt& a) {
    __try {
        if (a.detached) {
            if (a.published) FreeMeta(a.prior);
            else {
                NativeArray entries{};
                if (Field<uintptr_t>(a.manager, ConfigAt) == a.config && Read(a.config + ConfigEntriesAt, entries) &&
                    entries.data && entries.num > int(a.slot) && entries.max >= entries.num &&
                    reinterpret_cast<uintptr_t>(entries.data) + a.slot * sizeof(SlotMeta) == uintptr_t(a.entry)) {
                    const SlotMeta discarded = *a.entry;
                    *a.entry = a.prior;
                    FreeMeta(discarded);
                } else a.fatal = true;
            }
        }
        if (a.requestStarted && !Field<uintptr_t>(a.manager, PendingAt) &&
            !Field<uintptr_t>(a.manager, OtherPendingAt) && Field<DWORD>(a.manager, PendingSlotAt) == a.slot) {
            // Native completion resets this field when it unbinds; our private request never binds.
            Field<DWORD>(a.manager, PendingSlotAt) = a.published ? MAXDWORD : a.priorPendingSlot;
        }
        for (auto& file : a.file) FreeNative(file.bytes.data);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        a.error = GetExceptionCode();
        a.fatal = true;
    }
}

} // namespace
} // namespace FixedTimerSave

extern "C" __declspec(dllexport) int wsmod_save_fixed(void* lua) {
    using namespace FixedTimerSave;
    // AUTOSAVE.fixed("retry", "busy", "requested") runs in the claimed game-thread coroutine.
    // Lua takes the first of the returned stack values: 3 => retry, 2 => busy, 1 => requested.
    if (!lua || !RuntimeOwnsLua(lua) || InterlockedCompareExchange(&inUse, 1, 0)) return Busy;
    Attempt attempt{};
    active = &attempt;
    const int result = RunGuarded(attempt);
    active = nullptr;
    for (auto& file : attempt.file) {
        JoinStage(attempt, file);
        if (file.created) DeleteFileW(file.temp);
    }
    RestoreGameState(attempt);
    if (attempt.error) Log("timer save: slot=%lu status=%d error=0x%08lx", attempt.slot, result, attempt.error);
    if (attempt.fatal) {
        disabled = true;
        Log("timer save disabled after native or rollback failure");
    }
    InterlockedExchange(&inUse, 0);
    return result;
}
