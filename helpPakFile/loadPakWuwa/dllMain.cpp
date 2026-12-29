#include <Windows.h>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include "logger.h"

namespace fs = std::filesystem;

namespace UE
{
    struct FName     { int32_t ComparisonIndex, DisplayIndex; uint32_t Number; };
    struct FString   { wchar_t* Data = nullptr; int32_t Num = 0, Max = 0; };
    struct UClass;
    struct UObject   { void** VTable; uint32_t Flags; int32_t Index; UClass* Class; FName Name; uint32_t Pad; UObject* Outer; };
    struct UField    : UObject { UField* Next; };
    struct UStruct   : UField  { uint8_t Pad38[0x10]; UStruct* Super; UField* Children; uint8_t Pad58[0x60]; };
    struct UClass    : UStruct { uint8_t PadB8[0x20]; uint64_t CastFlags; uint8_t PadE0[0x48]; UObject* CDO; };
    struct UFunction : UStruct { uint32_t FuncFlags; uint8_t PadBC[0x24]; void* Exec; };
    struct UObjItem  { UObject* Object; uint8_t Pad[0x10]; };

    struct UObjArray
    {
        UObjItem** Objects; uint8_t Pad[0x8];
        int32_t MaxElements, NumElements, MaxChunks, NumChunks;

        UObject* Get(int32_t i) const
        {
            if (i < 0 || i >= NumElements || (i >> 16) >= NumChunks) return nullptr;
            UObjItem* c = Objects[i >> 16];
            return c ? c[i & 0xFFFF].Object : nullptr;
        }
    };

    struct MountPakArgs   { FString Path; int32_t Order; uint32_t Pad = 0; };
    struct RemoveSha1Args { FString Path; };
}

using AppendStringFn = void(*)(const UE::FName*, UE::FString&);
using ProcessEventFn = void(*)(const UE::UObject*, UE::UFunction*, void*);

static bool LooksLikeUserPtr(const void* p)
{
    const uintptr_t v = reinterpret_cast<uintptr_t>(p);
    return v >= 0x10000ULL && v <= 0x7FFFFFFFFFFFULL && (v & 7ULL) == 0;
}

static bool Readable(const void* p, size_t sz = sizeof(void*))
{
    MEMORY_BASIC_INFORMATION m{};
    if (!p || !VirtualQuery(p, &m, sizeof(m)) || m.State != MEM_COMMIT) return false;
    constexpr DWORD ok = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    return (m.Protect & ok) && !(m.Protect & (PAGE_GUARD | PAGE_NOACCESS)) &&
           (reinterpret_cast<uintptr_t>(p) + sz <= reinterpret_cast<uintptr_t>(m.BaseAddress) + m.RegionSize);
}

template <typename Fn>
static uintptr_t ScanRW(uintptr_t base, size_t imgSize, size_t itemSize, Fn&& pred)
{
    for (uintptr_t cur = base; cur < base + imgSize; )
    {
        MEMORY_BASIC_INFORMATION m{};
        if (!VirtualQuery(reinterpret_cast<void*>(cur), &m, sizeof(m)) || !m.RegionSize) break;
        const uintptr_t regEnd = reinterpret_cast<uintptr_t>(m.BaseAddress) + m.RegionSize;
        if (m.State == MEM_COMMIT && (m.Protect & (PAGE_READWRITE | PAGE_WRITECOPY)) && !(m.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
        {
            const uintptr_t s = (reinterpret_cast<uintptr_t>(m.BaseAddress) < base) ? base : reinterpret_cast<uintptr_t>(m.BaseAddress);
            const uintptr_t e = (regEnd < base + imgSize) ? regEnd : (base + imgSize);
            for (uintptr_t p = s; p + itemSize <= e; p += 8)
                if (pred(p, e)) return p;
        }
        cur = regEnd;
    }
    return 0;
}

struct NameResolver
{
    uint8_t**      Blocks = nullptr;
    uint32_t       Stride = 2, HeaderOff = 0, LenShift = 6;
    AppendStringFn AppendFn = nullptr;

    bool Ready() const { return Blocks || AppendFn; }

    bool Equals(const UE::FName& fn, const char* target, size_t targetLen) const
    {
        if (Blocks)
        {
            const uint32_t idx = static_cast<uint32_t>(fn.ComparisonIndex);
            const uint32_t blkIdx = idx >> 16, off = (idx & 0xFFFFu) * Stride;
            if (blkIdx < 8192)
            {
                const uint8_t* blk = Blocks[blkIdx];
                if (reinterpret_cast<uintptr_t>(blk) >= 0x10000ULL && reinterpret_cast<uintptr_t>(blk) <= 0x7FFFFFFFFFFFULL)
                {
                    const uint8_t* entry = blk + off;
                    const uint16_t hdr = *reinterpret_cast<const uint16_t*>(entry + HeaderOff);
                    if (!(hdr & 1) && (hdr >> LenShift) == targetLen)
                        return std::memcmp(entry + HeaderOff + 2, target, targetLen) == 0;
                }
            }
            return false;
        }
        if (AppendFn)
        {
            wchar_t buf[1024]{};
            UE::FString s{ buf, 0, 1024 };
            AppendFn(&fn, s);
            if (!s.Data) return false;
            for (size_t i = 0; i < targetLen; ++i)
                if (s.Data[i] != static_cast<wchar_t>(target[i])) return false;
            return s.Data[targetLen] == L'\0';
        }
        return false;
    }
};

static bool ValidGObjects(uintptr_t addr, uintptr_t base, size_t imgSize)
{
    const auto* a = reinterpret_cast<const UE::UObjArray*>(addr);
    // Kiem tra nhanh so nguyen truoc khi goi VirtualQuery
    if (a->MaxElements < 0x10000 || a->MaxElements > 0x4000000) return false;
    const int32_t minC = a->MaxElements / 0x10000;
    if (a->MaxChunks < minC || a->MaxChunks > minC + 2 || a->MaxChunks > 0x400) return false;
    if (a->NumElements < 0x1000 || a->NumElements > a->MaxElements) return false;
    const int32_t expC = (a->NumElements + 0xFFFF) / 0x10000;
    if (a->NumChunks < expC || a->NumChunks > expC + 1 || a->NumChunks > a->MaxChunks) return false;
    if (!LooksLikeUserPtr(a->Objects) || !Readable(a->Objects, sizeof(void*) * a->NumChunks)) return false;

    UE::UObject* o0 = a->Get(0);
    if (!LooksLikeUserPtr(o0) || !Readable(o0, sizeof(*o0)) || o0->Index != 0) return false;
    const uintptr_t vt = reinterpret_cast<uintptr_t>(o0->VTable);
    if (vt < base || vt >= base + imgSize) return false;
    UE::UObject* cls = reinterpret_cast<UE::UObject*>(o0->Class);
    return LooksLikeUserPtr(cls) && Readable(cls, sizeof(*cls)) && cls->Index > 0 && cls->Index < a->NumElements && a->Get(cls->Index) == cls;
}

static bool TryBlocks(uint8_t** blocks, UE::UObjArray* objs, NameResolver& out, bool checkBlocksPtr = true)
{
    // Loc nhanh con tro Blocks[0] truoc khi goi VirtualQuery
    if (checkBlocksPtr && !Readable(blocks, sizeof(void*) * 2)) return false;
    const uint8_t* b0 = blocks[0];
    if (!LooksLikeUserPtr(b0) || !Readable(b0, 48)) return false;

    uint32_t hdrOff = 0, stride = 0;
    if (!std::memcmp(b0 + 2, "None", 4))
        stride = !std::memcmp(b0 + 8, "ByteProperty", 12) ? 2 : (!std::memcmp(b0 + 10, "ByteProperty", 12) ? 4 : 0);
    else if (!std::memcmp(b0 + 6, "None", 4))
        { hdrOff = 4; stride = !std::memcmp(b0 + 16, "ByteProperty", 12) ? 2 : (!std::memcmp(b0 + 18, "ByteProperty", 12) ? 4 : 0); }
    if (!stride) return false;

    const uint16_t h0 = *reinterpret_cast<const uint16_t*>(b0 + hdrOff);
    UE::UObject* cls = reinterpret_cast<UE::UObject*>(objs->Get(0)->Class);
    for (uint32_t sh : { 6u, 1u, 5u, 2u, 4u, 3u })
    {
        if ((h0 >> sh) == 4)
        {
            NameResolver cand{ blocks, stride, hdrOff, sh, nullptr };
            if (cand.Equals(cls->Name, "Package", 7)) { out = cand; return true; }
        }
    }
    return false;
}

static bool InitCore(UE::UObjArray*& objs, NameResolver& names, ProcessEventFn& pe, int32_t& peIdx, uintptr_t& poolHint)
{
    const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const size_t imgSize = nt->OptionalHeader.SizeOfImage;
    const auto* secs = IMAGE_FIRST_SECTION(nt);

    if (!objs)
    {
        objs = reinterpret_cast<UE::UObjArray*>(ScanRW(base, imgSize, sizeof(UE::UObjArray),
            [&](uintptr_t p, uintptr_t) { return ValidGObjects(p, base, imgSize); }));
        if (!objs) return false;
    }

    if (!poolHint)
    {
        for (WORD s = 0; s < nt->FileHeader.NumberOfSections && !poolHint; ++s)
        {
            if (!(secs[s].Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
            const uintptr_t start = base + secs[s].VirtualAddress;
            const size_t sz = secs[s].Misc.VirtualSize;
            const auto* c = reinterpret_cast<const uint8_t*>(start);
            for (size_t i = 0; i + 21 <= sz; ++i)
            {
                if (c[i] == 0x48 && c[i + 1] == 0x8D && (c[i + 2] & 0xC7) == 0x05 && c[i + 7] == 0xEB &&
                    c[i + 9] == 0x48 && c[i + 10] == 0x8D && (c[i + 11] & 0xC7) == 0x05 && c[i + 16] == 0xE8)
                {
                    const uintptr_t t1 = start + i + 7 + *reinterpret_cast<const int32_t*>(c + i + 3);
                    const uintptr_t t2 = start + i + 16 + *reinterpret_cast<const int32_t*>(c + i + 12);
                    if (t1 == t2 && t1 >= base && t1 < base + imgSize) { poolHint = t1; break; }
                }
            }
        }
    }

    names = {};
    if (poolHint)
        for (uint32_t off = 0; off <= 0x40 && !names.Ready(); off += 4)
            TryBlocks(reinterpret_cast<uint8_t**>(poolHint + off), objs, names, true);

    if (!names.Ready())
    {
        ScanRW(base, imgSize, sizeof(void*) * 2, [&](uintptr_t p, uintptr_t regEnd)
        {
            const bool hasTwoPtrs = (p + sizeof(void*) * 2 <= regEnd);
            return hasTwoPtrs && TryBlocks(reinterpret_cast<uint8_t**>(p), objs, names, false);
        });
    }

    for (int pass = 0; pass < 2 && !names.Ready(); ++pass)
    {
        const uintptr_t hint = (pass == 0) ? poolHint : 0;
        if (pass == 1 && !poolHint) break;
        UE::UObject* cls = reinterpret_cast<UE::UObject*>(objs->Get(0)->Class);
        for (WORD s = 0; s < nt->FileHeader.NumberOfSections && !names.Ready(); ++s)
        {
            if (!(secs[s].Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
            const uintptr_t start = base + secs[s].VirtualAddress;
            const size_t sz = secs[s].Misc.VirtualSize;
            const auto* c = reinterpret_cast<const uint8_t*>(start);
            for (size_t i = 0; i + 27 <= sz; ++i)
            {
                if (c[i] != 0x48 || c[i + 1] != 0x89 || c[i + 2] != 0x5C || c[i + 3] != 0x24 ||
                    c[i + 5] != 0x48 || c[i + 6] != 0x89 || c[i + 7] != 0x74 || c[i + 8] != 0x24 ||
                    c[i + 10] != 0x57 || c[i + 11] != 0x48 || c[i + 12] != 0x83 || c[i + 13] != 0xEC || c[i + 14] != 0x20 ||
                    c[i + 15] != 0x80 || c[i + 16] != 0x3D || c[i + 21] != 0x00 ||
                    c[i + 22] != 0x48 || c[i + 23] != 0x8B || c[i + 24] != 0xF2) continue;

                bool ok = !hint && (c[i + 25] == 0x48 && c[i + 26] == 0x8B);
                for (size_t k = i + 22; hint && k + 7 < sz && k < i + 0x80 && !ok; ++k)
                    if ((c[k] == 0x48 || c[k] == 0x4C) && c[k + 1] == 0x8D && (c[k + 2] & 0xC7) == 0x05 &&
                        (start + k + 7 + *reinterpret_cast<const int32_t*>(c + k + 3)) == hint) ok = true;
                if (!ok) continue;

                NameResolver cand{ nullptr, 2, 0, 6, reinterpret_cast<AppendStringFn>(start + i) };
                if (cand.Equals(cls->Name, "Package", 7)) { names = cand; break; }
            }
        }
    }
    if (!names.Ready()) return false;

    void** vt = objs->Get(0)->VTable;
    peIdx = 0x49; pe = reinterpret_cast<ProcessEventFn>(vt[0x49]);
    for (int32_t idx = 0x30; idx < 0x70; ++idx)
    {
        const auto* fn = reinterpret_cast<const uint8_t*>(vt[idx]);
        if (!Readable(fn, 0x100)) continue;
        bool off = false, flg = false;
        for (size_t i = 0; i + 4 < 0x100; ++i)
        {
            if (fn[i] == 0xB8 && !fn[i + 1] && !fn[i + 2] && !fn[i + 3]) off = true;
            if ((!fn[i] && fn[i + 1] == 0x04 && !fn[i + 2] && !fn[i + 3]) ||
                (fn[i] == 0xB9 && !fn[i + 1] && !fn[i + 2] && !fn[i + 3])) flg = true;
        }
        if (off && flg) { peIdx = idx; pe = reinterpret_cast<ProcessEventFn>(vt[idx]); break; }
    }
    return true;
}

static UE::UClass* FindPakMountClass(UE::UObjArray* objs, const NameResolver& names)
{
    // Duyet theo chunk va loc nhanh bang UClass::StaticClass (obj0->Class->Class), khong goi VirtualQuery trong vong lap
    UE::UClass* uclassMeta = reinterpret_cast<UE::UClass*>(objs->Get(0)->Class)->Class;
    const int32_t total = objs->NumElements;

    for (int32_t cIdx = 0; cIdx < objs->NumChunks; ++cIdx)
    {
        UE::UObjItem* chunk = objs->Objects[cIdx];
        if (!chunk) continue;
        const int32_t remain = total - (cIdx << 16);
        const int32_t count = (remain > 0x10000) ? 0x10000 : remain;

        for (int32_t j = 0; j < count; ++j)
        {
            UE::UObject* o = chunk[j].Object;
            if (o && o->Class == uclassMeta && names.Equals(o->Name, "KuroPakMountStatic", 18))
                return static_cast<UE::UClass*>(o);
        }
    }
    return nullptr;
}

static void Invoke(ProcessEventFn pe, UE::UObject* obj, UE::UFunction* fn, void* args)
{
    const uint32_t saved = fn->FuncFlags;
    fn->FuncFlags |= 0x400;
    pe(obj, fn, args);
    fn->FuncFlags = saved;
}

DWORD WINAPI MainThread(LPVOID lpParam)
{
    HMODULE hMod = static_cast<HMODULE>(lpParam);
    Logger::Init("Log");
    LOG_SUCCESS("github.com/Lai-Hoang/wuwa-viet-hoa");

    const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
    UE::UObjArray* objs = nullptr;
    NameResolver names{};
    ProcessEventFn pe = nullptr;
    int32_t peIdx = -1;
    uintptr_t poolHint = 0;

    Sleep(1500);

    while (!InitCore(objs, names, pe, peIdx, poolHint))
    {
        /*LOG_WARNING("Waiting (GObjects=%s, PoolHint=0x%llX, NameReady=NO)...",
            objs ? "OK" : "NO", poolHint ? static_cast<unsigned long long>(poolHint - base) : 0ULL);*/
        Sleep(100);
    }

    LOG_SUCCESS("GObjects: 0x%llX | ProcessEvent: 0x%llX (0x%X)",
        static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(objs) - base),
        static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(pe) - base), peIdx);
    if (names.Blocks)
        LOG_SUCCESS("GNames  : 0x%llX (Stride=%u, Shift=%u)",
            static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(names.Blocks) - base), names.Stride, names.LenShift);
    if (names.AppendFn)
        LOG_SUCCESS("Append  : 0x%llX", static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(names.AppendFn) - base));

    UE::UClass* pakClass = nullptr;
    UE::UFunction *mountFn = nullptr, *sha1Fn = nullptr;
    while (!mountFn)
    {
        if (!pakClass) pakClass = FindPakMountClass(objs, names);
        if (pakClass && pakClass->CDO)
        {
            for (UE::UField* f = pakClass->Children; f; f = f->Next)
            {
                if (names.Equals(f->Name, "MountPak", 8)) mountFn = static_cast<UE::UFunction*>(f);
                else if (names.Equals(f->Name, "RemoveSha1Check", 15)) sha1Fn = static_cast<UE::UFunction*>(f);
            }
        }
        if (!mountFn) Sleep(100);
    }

    LOG_SUCCESS("MountPak: 0x%llX (Exec: 0x%llX)",
        static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(mountFn)),
        static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(mountFn->Exec) - base));

    char path[MAX_PATH]{};
    GetModuleFileNameA(hMod, path, MAX_PATH);
    fs::path pakDir = fs::path(path).parent_path() / "wuwaVietHoa";

    int mounted = 0;
    if (fs::exists(pakDir) && fs::is_directory(pakDir))
    {
        int32_t order = 46;
        for (const auto& e : fs::directory_iterator(pakDir))
        {
            if (!e.is_regular_file() || e.path().extension() != ".pak") continue;
            std::wstring wpath = e.path().wstring();
            const int32_t len = static_cast<int32_t>(wpath.size() + 1);
            UE::FString fpath{ const_cast<wchar_t*>(wpath.c_str()), len, len };

            UE::MountPakArgs mp{ fpath, order++ };
            Invoke(pe, pakClass->CDO, mountFn, &mp);
            if (sha1Fn) { UE::RemoveSha1Args sp{ fpath }; Invoke(pe, pakClass->CDO, sha1Fn, &sp); }
            LOG_SUCCESS("Mounted: %s", e.path().filename().string().c_str());
            ++mounted;
        }
    }
    if (!mounted) LOG_ERROR("No *.pak in: %s", pakDir.string().c_str());

    Sleep(3000);
    FreeConsole();
    FreeLibraryAndExitThread(hMod, 0);
    return 0;
}

BOOL APIENTRY DllMain(HMODULE hMod, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        DisableThreadLibraryCalls(hMod);
        if (HANDLE t = CreateThread(nullptr, 0, MainThread, hMod, 0, nullptr)) CloseHandle(t);
    }
    return TRUE;
}
