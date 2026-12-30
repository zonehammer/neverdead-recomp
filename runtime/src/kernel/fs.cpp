// Virtual file system + Nt*File imports.
//
// Guest paths look like "game:\media\foo.lu", "d:\...", "\Device\Cdrom0\..." or
// "\??\cache:\...". Drive-style prefixes go through a symbolic-link table, then
// device prefixes map onto host folders:
//   \Device\Cdrom0                  -> game/extracted (read-only)
//   \Device\Harddisk0\Partition1    -> game/hdd       (read/write)
//   \Device\Harddisk0\Cache0        -> game/hdd/cache (read/write)
#include "../game.h"
#include "fs.h"
#include "../options.h"
#include "../input.h"
#include "../music.h"
#include <atomic>
#include "kernel.h"
#include "objects.h"
#include "threads.h"

#include <cctype>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <set>
#include <vector>

namespace fs = std::filesystem;
#if GAME_DS
namespace nd::keyprompts
{
    bool IsTextureCache(const std::string& lowerName);
    void PatchRead(const std::string& cachePath, uint64_t fileOffset, uint32_t buffer, uint32_t length);
}
#endif

using namespace nd;

namespace nd::prompts
{
    std::filesystem::path SubstituteTexture(const std::filesystem::path& host, const std::filesystem::path& hddDir);
}

namespace
{
    constexpr uint32_t FILE_ATTRIBUTE_READONLY = 0x01;
    constexpr uint32_t FILE_ATTRIBUTE_DIRECTORY = 0x10;
    constexpr uint32_t FILE_ATTRIBUTE_NORMAL = 0x80;
    constexpr uint32_t STATUS_BUFFER_OVERFLOW = 0x80000005;

    struct Device
    {
        std::string prefix;     // lower-case, e.g. "\device\cdrom0"
        fs::path root;
        bool writable;
        const char* fsName;
        // Folders split across disc layers ("movies0", "movies1") presented as one ("movies").
        std::map<std::string, std::vector<fs::path>> unions; // lower-case name -> parts
    };

    std::mutex s_vfsLock;
    std::vector<Device> s_devices;
    std::map<std::string, std::string> s_symlinks; // "game:" -> "\device\cdrom0"
    uint64_t s_fixedFileTime = 0;
    fs::path s_hddDir;

    std::string Lower(std::string s)
    {
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(tolower(c)); });
        return s;
    }

    std::string NormalizeGuest(std::string p)
    {
        std::replace(p.begin(), p.end(), '/', '\\');
        if (p.rfind("\\??\\", 0) == 0)
            p = p.substr(4);
        // Collapse duplicate separators
        std::string r;
        for (char c : p)
            if (!(c == '\\' && !r.empty() && r.back() == '\\'))
                r.push_back(c);
        return r;
    }

    // Resolve one component against a host directory, case-insensitively.
    fs::path MatchComponent(const fs::path& dir, const std::string& name)
    {
        std::error_code ec;
        fs::path exact = dir / name;
        if (fs::exists(exact, ec))
            return exact;
        std::string want = Lower(name);
        for (auto& e : fs::directory_iterator(dir, ec))
            if (Lower(e.path().filename().string()) == want)
                return e.path();
        return exact;
    }

    struct Resolved
    {
        fs::path host;
        const Device* device = nullptr;
        bool ok = false;
        std::vector<fs::path> unionDirs; // set when the path is a merged folder itself
    };

    Resolved ResolveGuestPath(const std::string& guestIn)
    {
        std::string p = NormalizeGuest(guestIn);
        std::string lp = Lower(p);

        std::lock_guard lock(s_vfsLock);
        // Drive / symbolic link ("game:\x")
        size_t colon = lp.find(':');
        if (colon != std::string::npos && lp.find('\\') > colon)
        {
            auto it = s_symlinks.find(lp.substr(0, colon + 1));
            if (it == s_symlinks.end())
                return {};
            p = it->second + p.substr(colon + 1);
            lp = Lower(p);
        }

        const Device* best = nullptr;
        for (auto& d : s_devices)
        {
            if (lp.rfind(d.prefix, 0) == 0 && (lp.size() == d.prefix.size() || lp[d.prefix.size()] == '\\'))
                if (!best || d.prefix.size() > best->prefix.size())
                    best = &d;
        }
        if (!best)
            return {};

        std::vector<std::string> comps;
        std::string rest = p.substr(best->prefix.size());
        for (size_t i = 0; i < rest.size();)
        {
            size_t j = rest.find('\\', i);
            if (j == std::string::npos) j = rest.size();
            std::string comp = rest.substr(i, j - i);
            i = j + 1;
            if (comp.empty() || comp == ".")
                continue;
            if (comp == "..")
                return {}; // no escaping the device root
            comps.push_back(comp);
        }

        std::error_code ec;
        if (!comps.empty())
        {
            auto u = best->unions.find(Lower(comps[0]));
            if (u != best->unions.end() && !fs::exists(best->root / comps[0], ec))
            {
                const auto& parts = u->second;
                if (comps.size() == 1)
                    return { parts.front(), best, true, parts };
                for (const auto& part : parts)
                {
                    fs::path h = part;
                    for (size_t k = 1; k < comps.size(); k++)
                        h = MatchComponent(h, comps[k]);
                    if (fs::exists(h, ec))
                        return { h, best, true };
                }
                fs::path h = parts.front();
                for (size_t k = 1; k < comps.size(); k++)
                    h = MatchComponent(h, comps[k]);
                return { h, best, true };
            }
        }

        fs::path host = best->root;
        for (const auto& comp : comps)
            host = MatchComponent(host, comp);
        return { host, best, true };
    }

    // Video mode: while a Bink movie (.bik) is open the game runs at 30 FPS with
    // every kernel change waking every waiter. At full speed the movie decoder and
    // the GPU emulation race, and the top of the video flickers; this timing
    // avoids it. neverdead.ini video_mode = 0 turns it off.
    std::atomic<int> s_openVideos{ 0 };
    // Movie files open (any format): the pause menu's quit hint stays off.
    std::atomic<int> s_openMovies{ 0 };

    // Startup logo movies open now (input.cpp skips them with skip_intro).
    void IntroMovie(bool open)
    {
        static std::atomic<int> s_open{ 0 };
        int n = (s_open += open ? 1 : -1);
        SetIntroMoviePlaying(n > 0);
    }

    void VideoFileOpened(const std::string& name)
    {
        if (!options::VideoMode())
            return;
        if (s_openVideos.fetch_add(1) == 0)
        {
            options::SetFpsOverride(30);
            SetBroadcastWake(true);
            Log("Video mode on (%s): 30 FPS, broadcast wake-ups", name.c_str());
        }
    }

    void VideoFileClosed()
    {
        if (s_openVideos.fetch_sub(1) == 1)
        {
            options::SetFpsOverride(0);
            SetBroadcastWake(false);
            Log("Video mode off: back to %d FPS", options::Fps());
        }
    }

    // cache:\... (the game's replay cache in game\hdd\cache).
    static bool IsCachePath(const std::string& p)
    {
        static const char kPrefix[] = "cache:";
        if (p.size() < 6)
            return false;
        for (int i = 0; i < 6; i++)
            if (std::tolower((unsigned char)p[i]) != kPrefix[i])
                return false;
        return true;
    }

    struct KFile : KObject
    {
        KFile() : KObject(ObjType::File) {}
        ~KFile() override
        {
            if (fp)
                std::fclose(fp);
            // FileDispositionInformation: the game deletes its replay cache
            // (cache:\replay\..., boxer/render .replay and .fi, jpgs) this way at
            // the start of each fight. Honoured for the cache only, so nothing
            // the player keeps (saves, content) is ever removed by it.
            if (deleteOnClose && device && device->writable && !hostPath.empty() &&
                IsCachePath(guestPath))
            {
                std::error_code ec;
                fs::remove(hostPath, ec);   // a file, or an empty folder
            }
            if (video)
                VideoFileClosed();
            if (intro)
                IntroMovie(false);
            if (movie)
                s_openMovies--;
            if (!music.empty())
                music::GameMusicClosed(music);
        }
        bool video = false;     // a .bik movie: video mode while open
        bool intro = false;     // a startup logo movie (skip_intro)
        bool movie = false;     // a movie file (.bik, .vp6) is open
        std::string music;      // one of the game's music streams (mu_*.xma): its name
        bool textureCache = false;   // Fracture's B.Texture.cache (keyboard prompts)

        std::string guestPath;
        fs::path hostPath;
        const Device* device = nullptr;
        bool isDirectory = false;
        bool deleteOnClose = false;
        std::vector<fs::path> unionDirs;
        std::FILE* fp = nullptr;
        uint64_t position = 0;
        std::mutex lock;

        // Directory enumeration
        bool listed = false;
        std::vector<fs::directory_entry> entries;
        size_t next = 0;
        std::string pattern;
    };

    // Reads into guest memory through a host buffer. The OS can't take our
    // write-watch faults: reading straight into guest memory fails part-way
    // (a short read) if the GPU emulation re-protects a page in the meantime,
    // which PrepareHostWrite alone can't prevent. Copying ourselves takes the
    // faults like any guest write.
    size_t ReadToGuest(std::FILE* fp, uint32_t guest, size_t length)
    {
        static thread_local std::vector<uint8_t> bounce;
        if (bounce.size() < (1u << 20))
            bounce.resize(1u << 20);
        size_t total = 0;
        while (total < length)
        {
            size_t want = std::min(length - total, bounce.size());
            size_t got = std::fread(bounce.data(), 1, want, fp);
            std::memcpy(HostPtr(guest + uint32_t(total)), bounce.data(), got);
            total += got;
            if (got < want)
                break;
        }
        return total;
    }

    bool SeekTo(std::FILE* fp, uint64_t pos)
    {
#ifdef _WIN32
        return _fseeki64(fp, int64_t(pos), SEEK_SET) == 0;
#else
        return fseeko(fp, off_t(pos), SEEK_SET) == 0;
#endif
    }

    uint64_t FileSize(const KFile& f)
    {
        std::error_code ec;
        if (f.isDirectory)
            return 0;
        if (f.fp)
            std::fflush(f.fp);
        auto s = fs::file_size(f.hostPath, ec);
        return ec ? 0 : uint64_t(s);
    }

    uint32_t Attributes(const KFile& f)
    {
        if (f.isDirectory)
            return FILE_ATTRIBUTE_DIRECTORY;
        return f.device && !f.device->writable ? FILE_ATTRIBUTE_READONLY : FILE_ATTRIBUTE_NORMAL;
    }

    // FILE_NETWORK_OPEN_INFORMATION (0x38)
    void WriteNetworkOpenInfo(uint32_t p, uint64_t size, uint32_t attrs)
    {
        for (int i = 0; i < 4; i++)
            St64(p + i * 8, s_fixedFileTime);
        St64(p + 0x20, (size + 0xFFF) & ~0xFFFull);
        St64(p + 0x28, size);
        St32(p + 0x30, attrs);
        St32(p + 0x34, 0);
    }

    void CompleteIo(PPCContext& ctx, uint32_t ioStatus, uint32_t eventHandle, uint32_t apc, uint32_t status, uint32_t info)
    {
        if (ioStatus)
        {
            St32(ioStatus, status);
            St32(ioStatus + 4, info);
        }
        if (eventHandle)
        {
            if (auto e = LookupHandleAs<KEvent>(eventHandle, ObjType::Event))
            {
                {
                    std::lock_guard lock(DispatchLock());
                    e->Set(true);
                }
                DispatchNotify(e.get());
            }
        }
        if (apc)
        {
            // Completion routine (ApcRoutine(ApcContext, IoStatusBlock, 0)): queued to
            // this thread, run at its next alertable wait, as Xenia does. The low bit of
            // the routine address is a flag, not part of it.
            GuestThread* self = CurrentThread();
            if (self)
            {
                {
                    std::lock_guard lock(DispatchLock());
                    self->apcs.push_back({ apc & ~1u, Arg(ctx, 3), ioStatus, 0 });
                }
                DispatchNotify(self);
            }
            static std::atomic<int> logged{ 0 };
            if (logged++ < 1)
                Log("NtReadFile/NtWriteFile: completion routine %08X queued (APC)", apc);
        }
    }

    std::string PathFromObjectAttributes(uint32_t objAttr)
    {
        uint32_t root = Ld32(objAttr + 0);
        std::string name = ReadAnsiString(Ld32(objAttr + 4));
        if (root)
        {
            auto rootFile = LookupHandleAs<KFile>(root, ObjType::File);
            if (rootFile)
                name = rootFile->guestPath + "\\" + name;
        }
        return name;
    }

    bool WildcardMatch(const std::string& pat, const std::string& s)
    {
        size_t p = 0, i = 0, star = std::string::npos, mark = 0;
        while (i < s.size())
        {
            if (p < pat.size() && (pat[p] == '?' || tolower(pat[p]) == tolower(s[i]))) { p++; i++; }
            else if (p < pat.size() && pat[p] == '*') { star = p++; mark = i; }
            else if (star != std::string::npos) { p = star + 1; i = ++mark; }
            else return false;
        }
        while (p < pat.size() && pat[p] == '*') p++;
        return p == pat.size();
    }

    // Shared by NtCreateFile/NtOpenFile.
    uint32_t OpenFile(uint32_t handlePtr, uint32_t access, uint32_t objAttr, uint32_t ioStatus,
                      uint32_t disposition, uint32_t options)
    {
        constexpr uint32_t FILE_DIRECTORY_FILE = 0x1, FILE_NON_DIRECTORY_FILE = 0x40;
        enum { SUPERSEDE, OPEN, CREATE, OPEN_IF, OVERWRITE, OVERWRITE_IF };

        std::string guest = PathFromObjectAttributes(objAttr);
        Resolved r = ResolveGuestPath(guest);
        auto fail = [&](uint32_t status) {
            static int detailed = 0;
            if (detailed < 40)
            {
                detailed++;
                Log("open \"%s\" -> 0x%08X (access 0x%X, disposition %u, options 0x%X)%s", guest.c_str(), status, access,
                    disposition, options, CurrentGuestStack().c_str());
            }
            else
                Log("open \"%s\" -> 0x%08X", guest.c_str(), status);
            if (ioStatus) { St32(ioStatus, status); St32(ioStatus + 4, 0); }
            return status;
        };
        if (!r.ok)
            return fail(STATUS_OBJECT_PATH_NOT_FOUND);
#if GAME_CONAN
        // Diagnostics: which game code opens a menu (to find the pause state).
        if (guest.find("NSI_UI_") != std::string::npos)
            Log("UI: \"%s\" opened%s", guest.c_str(), CurrentGuestStack().c_str());
#endif
#if GAME_CONAN || GAME_ND
        // Button prompt sheets: PlayStation or keyboard / mouse art (prompts.cpp).
        if (!r.device->writable && disposition == OPEN)
            r.host = prompts::SubstituteTexture(r.host, s_hddDir);
#endif

        std::error_code ec;
        bool exists = fs::exists(r.host, ec);
        bool isDir = exists && fs::is_directory(r.host, ec);
        bool wantsWrite = disposition != OPEN || (access & 0x40000000 /* GENERIC_WRITE */) || (access & 0x2 /* FILE_WRITE_DATA */);
        uint32_t info = 1; // FILE_OPENED

        if (isDir && (options & FILE_NON_DIRECTORY_FILE))
            return fail(STATUS_FILE_IS_A_DIRECTORY);
        if (exists && !isDir && (options & FILE_DIRECTORY_FILE))
            return fail(STATUS_NOT_A_DIRECTORY);
        if (!exists && (disposition == OPEN || disposition == OVERWRITE))
            return fail(fs::exists(r.host.parent_path(), ec) ? STATUS_OBJECT_NAME_NOT_FOUND : STATUS_OBJECT_PATH_NOT_FOUND);
        if (exists && disposition == CREATE)
            return fail(STATUS_OBJECT_NAME_COLLISION);
        if (!r.device->writable && (!exists || (wantsWrite && !isDir && disposition != OPEN && disposition != OPEN_IF)))
            return fail(STATUS_ACCESS_DENIED);

        auto f = std::make_shared<KFile>();
        f->guestPath = NormalizeGuest(guest);
        f->hostPath = r.host;
        f->device = r.device;
        f->unionDirs = r.unionDirs;

        if (isDir || (!exists && (options & FILE_DIRECTORY_FILE)))
        {
            if (!exists)
            {
                if (!fs::create_directories(r.host, ec))
                    return fail(STATUS_ACCESS_DENIED);
                info = 2; // FILE_CREATED
            }
            f->isDirectory = true;
        }
        else
        {
            const char* mode = "rb";
            if (!exists) { mode = "w+b"; info = 2; }
            else if (disposition == SUPERSEDE || disposition == OVERWRITE || disposition == OVERWRITE_IF)
            { mode = "w+b"; info = disposition == SUPERSEDE ? 0 : 3; }
            else if (r.device->writable) mode = "r+b";
            if (!exists)
                fs::create_directories(r.host.parent_path(), ec);
            f->fp = std::fopen(r.host.string().c_str(), mode);
            if (!f->fp && std::string(mode) == "r+b")
                f->fp = std::fopen(r.host.string().c_str(), "rb");
            if (!f->fp)
                return fail(STATUS_ACCESS_DENIED);
        }

        if (!f->isDirectory)
        {
            std::string ext = r.host.extension().string();
            for (auto& c : ext)
                c = char(std::tolower((unsigned char)c));
            if (ext == ".bik" || ext == ".vp6")
            {
                f->movie = true;
                s_openMovies++;
            }
            if (ext == ".bik" && options::VideoMode())
            {
                f->video = true;
                VideoFileOpened(r.host.filename().string());
            }
#if GAME_DS
            // The texture cache: keyboard prompts (ds_keyprompts.cpp) patch its button icons as they're read.
            if (ext == ".cache")
            {
                std::string file = r.host.filename().string();
                for (auto& c : file)
                    c = char(std::tolower((unsigned char)c));
                if (keyprompts::IsTextureCache(file))
                    f->textureCache = true;
            }
#endif
            // The game's music (music.cpp plays your songs along with it).
            if (ext == ".xma")
            {
                std::string file = r.host.filename().string();
                for (auto& c : file)
                    c = char(std::tolower((unsigned char)c));
                if (file.rfind("mu_", 0) == 0)
                {
                    f->music = file;
                    music::GameMusicOpened(file);
                }
            }
#if GAME_DS
            // Fracture's startup logos are still images (four .png files,
            // shown one after another); A skips each. skip_intro presses A from
            // the first one until the title screen loads (F.Misc below; the
            // title music's first XMA kick in xma.cpp is the backstop).
            if (ext == ".png")
            {
                std::string file = r.host.filename().string();
                for (auto& c : file)
                    c = char(std::tolower((unsigned char)c));
                static bool started = false;
                if (file == "d3publisherlogo_colo.png" && !started)
                {
                    started = true;
                    SetIntroMoviePlaying(true);
                }
            }
            // The title screen loads its front-end data just before it takes
            // input: stop pressing there, or a press would go past the title.
            if (ext == ".cache")
            {
                std::string file = r.host.filename().string();
                for (auto& c : file)
                    c = char(std::tolower((unsigned char)c));
                if (file.rfind("f.misc", 0) == 0)
                    SetIntroMoviePlaying(false);
            }
#endif
#if GAME_ND
            // The Konami logo is a still picture, up from about here until
            // rebellion.bik opens: skip_intro presses Start through it too.
            if (ext == ".guibe")
            {
                std::string file = r.host.filename().string();
                for (auto& c : file)
                    c = char(std::tolower((unsigned char)c));
                static std::atomic<bool> started{ false };
                if (file == "loadinginitial.guibe" && !started.exchange(true))
                    SetIntroMoviePlaying(true);
            }
#endif
            // The logo and legal movies at startup: skip_intro presses a button
            // to skip them (a missing movie is a "dirty disc" to the game).
            if (ext == ".bik")
            {
                std::string file = r.host.filename().string();
                for (auto& c : file)
                    c = char(std::tolower((unsigned char)c));
#if GAME_WET
                if (file == "bethesda_logo.bik" || file == "a2m_logo.bik" || file == "variouslogos.bik" ||
                    file == "bethsofta2m_legaltext.bik")
#elif GAME_ND
                if (file == "rebellion.bik")
#else
                if (file == "thq_logo_hd.bik" || file == "paradoxcp_logo.bik" || file == "nsi_logo.bik" ||
                    file == "title_legal.bik")
#endif
                {
                    f->intro = true;
                    IntroMovie(true);
                }
            }
        }
        St32(handlePtr, CreateHandle(f));
        if (ioStatus) { St32(ioStatus, STATUS_SUCCESS); St32(ioStatus + 4, info); }
        Log("open \"%s\" -> %s%s", guest.c_str(), r.host.string().c_str(), f->isDirectory ? " (dir)" : "");
        return STATUS_SUCCESS;
    }
}

namespace nd
{
    bool MoviePlaying() { return s_openMovies.load() > 0; }

    void InitFileSystem(const fs::path& gameDir, const fs::path& hddDir)
    {
        std::error_code ec;
        fs::create_directories(hddDir / "cache", ec);
        s_fixedFileTime = CurrentFileTime();
        s_hddDir = hddDir;
        std::lock_guard lock(s_vfsLock);
        s_devices = {
            { "\\device\\cdrom0", gameDir, false, "GDFX" },
            { "\\device\\harddisk0\\partition1", hddDir, true, "FATX" },
            { "\\device\\harddisk0\\cache0", hddDir / "cache", true, "FATX" },
        };
        s_symlinks = {
            { "game:", "\\device\\cdrom0" },
            { "d:", "\\device\\cdrom0" },
            { "hdd:", "\\device\\harddisk0\\partition1" },
            { "cache:", "\\device\\harddisk0\\cache0" },
        };
        Log("VFS: game: -> %s (read-only), hdd: -> %s", gameDir.string().c_str(), hddDir.string().c_str());

        // Dual-layer discs split big folders as name0, name1, ... with no "name";
        // the title asks for "name". Present the parts as one folder (lowest first).
        std::map<std::string, std::vector<std::pair<int, fs::path>>> groups;
        for (auto& e : fs::directory_iterator(gameDir, ec))
        {
            if (!e.is_directory(ec))
                continue;
            std::string name = e.path().filename().string();
            size_t k = name.size();
            while (k > 0 && isdigit((unsigned char)name[k - 1]))
                k--;
            if (k == 0 || k == name.size())
                continue;
            groups[Lower(name.substr(0, k))].push_back({ std::stoi(name.substr(k)), e.path() });
        }
        for (auto& [stem, parts] : groups)
        {
            if (parts.size() < 2 || fs::exists(gameDir / stem, ec))
                continue;
            std::sort(parts.begin(), parts.end());
            auto& list = s_devices[0].unions[stem];
            std::string names;
            for (auto& [n, path] : parts)
            {
                list.push_back(path);
                names += (names.empty() ? "" : " + ") + path.filename().string();
            }
            Log("VFS: game:\\%s = %s (disc layers merged)", stem.c_str(), names.c_str());
        }
    }

    fs::path HddRoot() { return s_hddDir; }

    void MountHostFolder(const std::string& root, const fs::path& host, bool writable)
    {
        std::string r = Lower(root);
        if (!r.empty() && r.back() == ':')
            r.pop_back();
        std::string prefix = "\\device\\content\\" + r;
        std::lock_guard lock(s_vfsLock);
        s_devices.erase(std::remove_if(s_devices.begin(), s_devices.end(),
                                       [&](const Device& d) { return d.prefix == prefix; }), s_devices.end());
        s_devices.push_back({ prefix, host, writable, "FATX" });
        s_symlinks[r + ":"] = prefix;
        Log("VFS: %s: -> %s", r.c_str(), host.string().c_str());
    }

    bool UnmountHostFolder(const std::string& root)
    {
        std::string r = Lower(root);
        if (!r.empty() && r.back() == ':')
            r.pop_back();
        std::string prefix = "\\device\\content\\" + r;
        std::lock_guard lock(s_vfsLock);
        bool found = s_symlinks.erase(r + ":") != 0;
        s_devices.erase(std::remove_if(s_devices.begin(), s_devices.end(),
                                       [&](const Device& d) { return d.prefix == prefix; }), s_devices.end());
        return found;
    }
}

// ---------------------------------------------------------------------------
// Imports
// ---------------------------------------------------------------------------

// NtCreateFile(handle*, access, obj_attr*, io_status*, allocation_size*, file_attributes,
//              share_access, creation_disposition, create_options)
GUEST_IMPORT(NtCreateFile)
{
    SetCurrentImport("NtCreateFile");
    Ret(ctx, OpenFile(Arg(ctx, 0), Arg(ctx, 1), Arg(ctx, 2), Arg(ctx, 3), Arg(ctx, 7), Arg(ctx, 8)));
}

// NtOpenFile(handle*, access, obj_attr*, io_status*, share_access, open_options)
GUEST_IMPORT(NtOpenFile)
{
    SetCurrentImport("NtOpenFile");
    Ret(ctx, OpenFile(Arg(ctx, 0), Arg(ctx, 1), Arg(ctx, 2), Arg(ctx, 3), 1 /* FILE_OPEN */, Arg(ctx, 5)));
}

// NtReadFile(handle, event, apc_routine, apc_context, io_status*, buffer, length, byte_offset*)
GUEST_IMPORT(NtReadFile)
{
    auto f = LookupHandleAs<KFile>(Arg(ctx, 0), ObjType::File);
    if (!f || !f->fp)
        return Ret(ctx, STATUS_INVALID_HANDLE);
    uint32_t buffer = Arg(ctx, 5), length = Arg(ctx, 6), offPtr = Arg(ctx, 7);
    size_t got;
    {
        std::lock_guard lock(f->lock);
        if (offPtr)
        {
            uint64_t off = Ld64(offPtr);
            if (off != 0xFFFFFFFFFFFFFFFEull) // FILE_USE_FILE_POINTER_POSITION
                f->position = off;
        }
        SeekTo(f->fp, f->position);
        PrepareHostWrite(buffer, length);
        got = ReadToGuest(f->fp, buffer, length);
#if GAME_DS
        if (f->textureCache && got)
            keyprompts::PatchRead(f->hostPath.string(), f->position, buffer, uint32_t(got));
#endif
        f->position += got;
        music::GameRead(buffer, uint32_t(got), !f->music.empty());
    }
    uint32_t status = (got == 0 && length > 0) ? STATUS_END_OF_FILE : STATUS_SUCCESS;
    CompleteIo(ctx, Arg(ctx, 4), Arg(ctx, 1), Arg(ctx, 2), status, uint32_t(got));
    Ret(ctx, status);
}

// NtReadFileScatter(handle, event, apc, apc_ctx, io_status*, FILE_SEGMENT_ELEMENT[], length, byte_offset*)
// Each segment is one 4 KB page; elements are 8 bytes (64-bit pointer, low half used).
GUEST_IMPORT(NtReadFileScatter)
{
    auto f = LookupHandleAs<KFile>(Arg(ctx, 0), ObjType::File);
    if (!f || !f->fp)
        return Ret(ctx, STATUS_INVALID_HANDLE);
    uint32_t segs = Arg(ctx, 5), length = Arg(ctx, 6), offPtr = Arg(ctx, 7);
    size_t total = 0;
    {
        std::lock_guard lock(f->lock);
        if (offPtr && Ld64(offPtr) != 0xFFFFFFFFFFFFFFFEull)
            f->position = Ld64(offPtr);
        SeekTo(f->fp, f->position);
        for (uint32_t i = 0; total < length; i++)
        {
            uint32_t page = Ld32(segs + i * 8 + 4);
            size_t want = std::min<size_t>(0x1000, length - total);
            PrepareHostWrite(page, want);
            size_t got = ReadToGuest(f->fp, page, want);
            music::GameRead(page, uint32_t(got), !f->music.empty());
            total += got;
            if (got < want)
                break;
        }
        f->position += total;
    }
    TraceCall("NtReadFileScatter", ctx, "segment layout unverified");
    uint32_t status = (total == 0 && length > 0) ? STATUS_END_OF_FILE : STATUS_SUCCESS;
    CompleteIo(ctx, Arg(ctx, 4), Arg(ctx, 1), Arg(ctx, 2), status, uint32_t(total));
    Ret(ctx, status);
}

// NtWriteFile(handle, event, apc_routine, apc_context, io_status*, buffer, length, byte_offset*)
GUEST_IMPORT(NtWriteFile)
{
    auto f = LookupHandleAs<KFile>(Arg(ctx, 0), ObjType::File);
    if (!f || !f->fp)
        return Ret(ctx, STATUS_INVALID_HANDLE);
    if (!f->device->writable)
        return Ret(ctx, STATUS_ACCESS_DENIED);
    uint32_t buffer = Arg(ctx, 5), length = Arg(ctx, 6), offPtr = Arg(ctx, 7);
    size_t put;
    {
        std::lock_guard lock(f->lock);
        if (offPtr && Ld64(offPtr) != 0xFFFFFFFFFFFFFFFEull)
            f->position = Ld64(offPtr);
        SeekTo(f->fp, f->position);
        put = std::fwrite(HostPtr(buffer), 1, length, f->fp);
        f->position += put;
    }
    CompleteIo(ctx, Arg(ctx, 4), Arg(ctx, 1), Arg(ctx, 2), STATUS_SUCCESS, uint32_t(put));
    Ret(ctx, STATUS_SUCCESS);
}

GUEST_IMPORT(NtFlushBuffersFile)
{
    auto f = LookupHandleAs<KFile>(Arg(ctx, 0), ObjType::File);
    if (f && f->fp)
        std::fflush(f->fp);
    if (Arg(ctx, 1)) { St32(Arg(ctx, 1), STATUS_SUCCESS); St32(Arg(ctx, 1) + 4, 0); }
    Ret(ctx, STATUS_SUCCESS);
}

// NtQueryInformationFile(handle, io_status*, info*, length, class)
GUEST_IMPORT(NtQueryInformationFile)
{
    auto f = LookupHandleAs<KFile>(Arg(ctx, 0), ObjType::File);
    if (!f)
        return Ret(ctx, STATUS_INVALID_HANDLE);
    uint32_t io = Arg(ctx, 1), info = Arg(ctx, 2), cls = Arg(ctx, 4);
    uint64_t size = FileSize(*f);
    uint32_t written;
    switch (cls)
    {
    case 4: // FileBasicInformation
        for (int i = 0; i < 4; i++) St64(info + i * 8, s_fixedFileTime);
        St32(info + 0x20, Attributes(*f));
        St32(info + 0x24, 0);
        written = 0x28;
        break;
    case 5: // FileStandardInformation
        St64(info + 0x00, (size + 0xFFF) & ~0xFFFull);
        St64(info + 0x08, size);
        St32(info + 0x10, 1);
        St8(info + 0x14, f->deleteOnClose);
        St8(info + 0x15, f->isDirectory);
        St16(info + 0x16, 0);
        written = 0x18;
        break;
    case 6: // FileInternalInformation
        St64(info, std::hash<std::string>{}(f->hostPath.string()));
        written = 8;
        break;
    case 14: // FilePositionInformation
        St64(info, f->position);
        written = 8;
        break;
    case 20: // FileEndOfFileInformation
        St64(info, size);
        written = 8;
        break;
    case 34: // FileNetworkOpenInformation
        WriteNetworkOpenInfo(info, size, Attributes(*f));
        written = 0x38;
        break;
    case 26: // FileXctdCompressionInformation: unsupported on the console's own discs too (Xenia)
    case 27: // Splatterhouse asks this of every file it opens; only when it fails does the game
             // look for the XCompress magic itself (sub_829F5600), so it must fail, quietly.
        return Ret(ctx, STATUS_INVALID_PARAMETER);
    default:
        Log("NtQueryInformationFile: unsupported class %u on \"%s\"", cls, f->guestPath.c_str());
        return Ret(ctx, STATUS_INVALID_INFO_CLASS);
    }
    if (io) { St32(io, STATUS_SUCCESS); St32(io + 4, written); }
    Ret(ctx, STATUS_SUCCESS);
}

// NtSetInformationFile(handle, io_status*, info*, length, class)
GUEST_IMPORT(NtSetInformationFile)
{
    auto f = LookupHandleAs<KFile>(Arg(ctx, 0), ObjType::File);
    if (!f)
        return Ret(ctx, STATUS_INVALID_HANDLE);
    uint32_t io = Arg(ctx, 1), info = Arg(ctx, 2), cls = Arg(ctx, 4);
    std::error_code ec;
    switch (cls)
    {
    case 14: // FilePositionInformation
    {
        std::lock_guard lock(f->lock);
        f->position = Ld64(info);
        break;
    }
    case 19: // FileAllocationInformation
    case 20: // FileEndOfFileInformation
        if (!f->device->writable)
            return Ret(ctx, STATUS_ACCESS_DENIED);
        if (f->fp) std::fflush(f->fp);
        fs::resize_file(f->hostPath, Ld64(info), ec);
        break;
    case 13: // FileDispositionInformation
        f->deleteOnClose = Ld8(info) != 0;
        if (f->deleteOnClose)
            TraceCall("NtSetInformationFile", ctx, IsCachePath(f->guestPath) ? "delete-on-close (cache: deleted when closed)" : "delete-on-close requested (ignored outside cache:)");
        break;
    case 4:  // FileBasicInformation (timestamps/attributes): ignore
        break;
    default:
        Log("NtSetInformationFile: unsupported class %u on \"%s\"", cls, f->guestPath.c_str());
        return Ret(ctx, STATUS_INVALID_INFO_CLASS);
    }
    if (io) { St32(io, STATUS_SUCCESS); St32(io + 4, 0); }
    Ret(ctx, STATUS_SUCCESS);
}

// NtQueryFullAttributesFile(obj_attr*, FILE_NETWORK_OPEN_INFORMATION*)
GUEST_IMPORT(NtQueryFullAttributesFile)
{
    std::string guest = PathFromObjectAttributes(Arg(ctx, 0));
    Resolved r = ResolveGuestPath(guest);
    std::error_code ec;
    if (!r.ok || !fs::exists(r.host, ec))
        return Ret(ctx, STATUS_OBJECT_NAME_NOT_FOUND);
    bool dir = fs::is_directory(r.host, ec);
    uint64_t size = dir ? 0 : uint64_t(fs::file_size(r.host, ec));
    WriteNetworkOpenInfo(Arg(ctx, 1), size,
                         dir ? FILE_ATTRIBUTE_DIRECTORY : (r.device->writable ? FILE_ATTRIBUTE_NORMAL : FILE_ATTRIBUTE_READONLY));
    Ret(ctx, STATUS_SUCCESS);
}

// NtQueryVolumeInformationFile(handle, io_status*, info*, length, class)
GUEST_IMPORT(NtQueryVolumeInformationFile)
{
    auto f = LookupHandleAs<KFile>(Arg(ctx, 0), ObjType::File);
    if (!f)
        return Ret(ctx, STATUS_INVALID_HANDLE);
    uint32_t io = Arg(ctx, 1), info = Arg(ctx, 2), cls = Arg(ctx, 4), written;
    switch (cls)
    {
    case 1: // FileFsVolumeInformation
        St64(info, s_fixedFileTime);
        St32(info + 8, 0x12345678);   // serial
        St32(info + 12, 0);           // label length
        St8(info + 16, 0);            // supports objects
        written = 0x14;
        break;
    case 3: // FileFsSizeInformation: 16 KB clusters
        St64(info + 0, 0x40000);      // total units (4 GB)
        St64(info + 8, 0x20000);      // free units (2 GB)
        St32(info + 16, 32);          // sectors per unit
        St32(info + 20, 512);         // bytes per sector
        written = 0x18;
        break;
    case 5: // FileFsAttributeInformation
    {
        const char* name = f->device->fsName;
        St32(info + 0, 0);
        St32(info + 4, 255);
        St32(info + 8, uint32_t(strlen(name)));
        std::memcpy(HostPtr(info + 12), name, strlen(name));
        written = 12 + uint32_t(strlen(name));
        break;
    }
    default:
        Log("NtQueryVolumeInformationFile: unsupported class %u", cls);
        return Ret(ctx, STATUS_INVALID_INFO_CLASS);
    }
    if (io) { St32(io, STATUS_SUCCESS); St32(io + 4, written); }
    Ret(ctx, STATUS_SUCCESS);
}

// NtQueryDirectoryFile(handle, event, apc, apc_ctx, io_status*, info*, length, file_name*, restart_scan)
// Returns one FILE_DIRECTORY_INFORMATION entry per call (ANSI names on the 360).
GUEST_IMPORT(NtQueryDirectoryFile)
{
    auto f = LookupHandleAs<KFile>(Arg(ctx, 0), ObjType::File);
    if (!f || !f->isDirectory)
        return Ret(ctx, STATUS_INVALID_HANDLE);
    uint32_t io = Arg(ctx, 4), info = Arg(ctx, 5), length = Arg(ctx, 6), namePtr = Arg(ctx, 7);
    bool restart = Arg(ctx, 8) != 0;

    std::lock_guard lock(f->lock);
    if (!f->listed || restart)
    {
        std::error_code ec;
        f->entries.clear();
        std::vector<fs::path> dirs = f->unionDirs.empty() ? std::vector<fs::path>{ f->hostPath } : f->unionDirs;
        std::set<std::string> seen;
        for (const auto& dir : dirs)
            for (auto& e : fs::directory_iterator(dir, ec))
                if (seen.insert(Lower(e.path().filename().string())).second)
                    f->entries.push_back(e);
        std::sort(f->entries.begin(), f->entries.end(),
                  [](auto& a, auto& b) { return a.path().filename().string() < b.path().filename().string(); });
        f->pattern = namePtr ? ReadAnsiString(namePtr) : "*";
        if (f->pattern.empty())
            f->pattern = "*";
        f->next = 0;
        f->listed = true;
    }

    while (f->next < f->entries.size())
    {
        auto& e = f->entries[f->next];
        std::string name = e.path().filename().string();
        if (!WildcardMatch(f->pattern, name))
        {
            f->next++;
            continue;
        }
        if (length < 0x40 + name.size())
            return Ret(ctx, STATUS_BUFFER_OVERFLOW);
        f->next++;
        std::error_code ec;
        bool dir = e.is_directory(ec);
        uint64_t size = dir ? 0 : uint64_t(e.file_size(ec));
        St32(info + 0x00, 0);                    // next entry offset
        St32(info + 0x04, uint32_t(f->next));    // file index
        for (int i = 0; i < 4; i++)
            St64(info + 0x08 + i * 8, s_fixedFileTime);
        St64(info + 0x28, size);
        St64(info + 0x30, (size + 0xFFF) & ~0xFFFull);
        St32(info + 0x38, dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL);
        St32(info + 0x3C, uint32_t(name.size()));
        std::memcpy(HostPtr(info + 0x40), name.data(), name.size());
        if (io) { St32(io, STATUS_SUCCESS); St32(io + 4, 0x40 + uint32_t(name.size())); }
        return Ret(ctx, STATUS_SUCCESS);
    }
    if (io) { St32(io, STATUS_NO_MORE_FILES); St32(io + 4, 0); }
    Ret(ctx, STATUS_NO_MORE_FILES);
}

// ObCreateSymbolicLink(ANSI_STRING* link, ANSI_STRING* target)
GUEST_IMPORT(ObCreateSymbolicLink)
{
    std::string link = Lower(NormalizeGuest(ReadAnsiString(Arg(ctx, 0))));
    std::string target = Lower(NormalizeGuest(ReadAnsiString(Arg(ctx, 1))));
    if (!link.empty() && link.back() == '\\')
        link.pop_back();
    while (!target.empty() && target.back() == '\\')
        target.pop_back();
    {
        std::lock_guard lock(s_vfsLock);
        s_symlinks[link] = target;
    }
    Log("ObCreateSymbolicLink %s -> %s", link.c_str(), target.c_str());
    Ret(ctx, STATUS_SUCCESS);
}

GUEST_IMPORT(ObDeleteSymbolicLink)
{
    std::string link = Lower(NormalizeGuest(ReadAnsiString(Arg(ctx, 0))));
    std::lock_guard lock(s_vfsLock);
    s_symlinks.erase(link);
    Ret(ctx, STATUS_SUCCESS);
}

GUEST_IMPORT(IoDismountVolume) { Ret(ctx, STATUS_SUCCESS); }
GUEST_IMPORT(IoDismountVolumeByFileHandle) { Ret(ctx, STATUS_SUCCESS); }
