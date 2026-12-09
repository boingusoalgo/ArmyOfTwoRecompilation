// texture_pack.cpp - Runtime side of texture packs (see texture_pack.h): the
// cvars, the background index, preload and on-demand reads of the pack
// folder, and the background dump writer.
#include "texture_pack.h"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include <rex/cvar.h>
#include <rex/runtime.h>
#include <rex/system/xmemory.h>

#include "renderer.h"

REXCVAR_DEFINE_BOOL(ao2_texture_pack, false, "GPU",
                    "Replace game textures with the DDS files in ao2_texture_pack_dir (named by their fingerprint)");
REXCVAR_DEFINE_STRING(ao2_texture_pack_dir, "", "GPU",
                      "Folder of the texture pack (subfolders too); empty = 'textures' next to the executable");
REXCVAR_DEFINE_BOOL(ao2_texture_pack_preload, true, "GPU",
                    "Read the whole texture pack into memory in the background at start, so textures need no disk reads "
                    "when they first appear (up to ao2_texture_pack_cache_mb)");
REXCVAR_DEFINE_INT32(ao2_texture_pack_cache_mb, 0, "GPU",
                     "Memory for the texture pack's files, in MB; 0 = half of the memory free at start");
REXCVAR_DEFINE_BOOL(ao2_texture_pack_level_preload, true, "GPU",
                    "On each loading screen, create the pack textures the level used the last times in video memory "
                    "(recorded in ao2_texture_levels_dir), and free the last level's");
REXCVAR_DEFINE_INT32(ao2_texture_pack_vram_mb, 0, "GPU",
                     "Video memory for a level's pack textures, in MB; 0 = what the system allows less the game's own "
                     "use and 2 GB");
REXCVAR_DEFINE_STRING(ao2_texture_levels_dir, "", "GPU",
                      "Folder of the per-level texture records; empty = 'texture_levels' next to the executable");
REXCVAR_DEFINE_BOOL(ao2_texture_dump, false, "GPU",
                    "Write every replaceable texture the game shows to ao2_texture_dump_dir as <fingerprint>.dds");
REXCVAR_DEFINE_STRING(ao2_texture_dump_dir, "", "GPU",
                      "Folder for dumped textures; empty = 'texture_dump' next to the executable");

namespace fs = std::filesystem;

namespace ao2::gpu::texture_pack
{
  namespace
  {
    fs::path ExeDir()
    {
      wchar_t buffer[MAX_PATH * 4];
      DWORD n = GetModuleFileNameW(nullptr, buffer, DWORD(std::size(buffer)));
      if (!n || n >= std::size(buffer))
      {
        return fs::current_path();
      }
      return fs::path(std::wstring(buffer, n)).parent_path();
    }

    fs::path Folder(const std::string &setting, const wchar_t *default_name)
    {
      if (setting.empty())
      {
        return ExeDir() / default_name;
      }
      // Cvar strings are UTF-8 (the launcher passes paths that way).
      fs::path p(std::u8string(reinterpret_cast<const char8_t *>(setting.data()), setting.size()));
      return p.is_absolute() ? p : ExeDir() / p;
    }

    std::string Utf8(const fs::path &p)
    {
      std::u8string s = p.u8string();
      return std::string(reinterpret_cast<const char *>(s.data()), s.size());
    }

    // ---- Pack index and loader ----
    //
    // Start() indexes the folder on a thread of its own; then worker threads
    // read and parse the files: first the ones the renderer asked for
    // (`urgent`), then, with ao2_texture_pack_preload, all the others in
    // order until the cache holds ao2_texture_pack_cache_mb. The renderer
    // never reads a file itself (Get).

    struct CacheEntry
    {
      std::shared_ptr<const DdsImage> image;
      size_t bytes = 0;
      bool queued = false; // in `urgent`, or being read
      bool keep = false;   // stays after the renderer took it (within the budget)
    };

    struct Pack
    {
      std::once_flag started;
      std::mutex mutex;
      std::condition_variable wake, scanned_cv;
      bool scanned = false; // `files` and `order` are complete (never change after)
      fs::path folder;
      std::unordered_map<uint64_t, fs::path> files;
      std::vector<uint64_t> order; // preload order
      size_t next_preload = 0;
      bool preload_stopped = false;
      std::deque<uint64_t> urgent;
      std::unordered_map<uint64_t, CacheEntry> cache;
      std::unordered_set<uint64_t> unusable;
      size_t cached_bytes = 0, budget = 0;
      size_t preloaded = 0, preloaded_bytes = 0, on_demand = 0;
      std::chrono::steady_clock::time_point start_time;
      unsigned busy = 0, workers = 0;
      bool preload_logged = false;
    };
    Pack &ThePack()
    {
      static Pack *pack = new Pack; // lives until exit; the workers are detached
      return *pack;
    }

    size_t Budget()
    {
      int32_t mb = REXCVAR_GET(ao2_texture_pack_cache_mb);
      if (mb > 0)
      {
        return size_t(mb) << 20;
      }
      // Auto: half of the memory that is free now.
      MEMORYSTATUSEX ms = {sizeof(ms)};
      if (GlobalMemoryStatusEx(&ms))
      {
        return size_t(ms.ullAvailPhys / 2);
      }
      return size_t(2048) << 20;
    }

    void Scan(Pack &p)
    {
      fs::path folder = Folder(REXCVAR_GET(ao2_texture_pack_dir), L"textures");
      std::unordered_map<uint64_t, fs::path> files;
      std::vector<std::pair<fs::path, uint64_t>> listed;
      std::error_code ec;
      if (!fs::is_directory(folder, ec))
      {
        NativeLog("texture pack: folder %s not found, nothing replaced\n", Utf8(folder).c_str());
      }
      else
      {
        size_t duplicates = 0;
        for (fs::recursive_directory_iterator it(folder, fs::directory_options::skip_permission_denied, ec), end;
             !ec && it != end; it.increment(ec))
        {
          if (!it->is_regular_file(ec))
          {
            continue;
          }
          const fs::path &path = it->path();
          std::string ext = Utf8(path.extension());
          for (char &c : ext)
          {
            c = char(std::tolower(uint8_t(c)));
          }
          if (ext != ".dds")
          {
            continue;
          }
          uint64_t fp = ParseFingerprintName(Utf8(path.stem()));
          if (!fp)
          {
            continue;
          }
          if (!files.emplace(fp, path).second)
          {
            ++duplicates;
            NativeLog("texture pack: %s ignored, %s has the same fingerprint\n", Utf8(path).c_str(),
                      Utf8(files[fp]).c_str());
            continue;
          }
          listed.emplace_back(path, fp);
        }
        NativeLog("texture pack: %zu textures in %s (%zu duplicates ignored), indexed in %.0f ms\n", files.size(),
                  Utf8(folder).c_str(), duplicates,
                  std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - p.start_time).count());
      }
      // Preload in path order: files of one folder (often one area or
      // character) next to each other on the disk and in the cache.
      std::sort(listed.begin(), listed.end());
      std::vector<uint64_t> order;
      order.reserve(listed.size());
      for (auto &l : listed)
      {
        order.push_back(l.second);
      }
      {
        std::lock_guard lock(p.mutex);
        p.folder = std::move(folder);
        p.files = std::move(files);
        p.order = std::move(order);
        p.preload_stopped = !REXCVAR_GET(ao2_texture_pack_preload);
        p.scanned = true;
      }
      p.scanned_cv.notify_all();
      p.wake.notify_all();
    }

    // The file read and parsed; null (logged) if unusable.
    std::shared_ptr<const DdsImage> ReadFile(const fs::path &path)
    {
      std::ifstream f(path, std::ios::binary | std::ios::ate);
      std::vector<uint8_t> bytes;
      if (f)
      {
        std::streamoff size = f.tellg();
        if (size > 0 && size < (std::streamoff(1) << 31))
        {
          bytes.resize(size_t(size));
          f.seekg(0);
          f.read(reinterpret_cast<char *>(bytes.data()), size);
          if (!f)
            bytes.clear();
        }
      }
      auto img = std::make_shared<DdsImage>();
      std::string error = "cannot be read";
      if (bytes.empty() || !ParseDds(bytes.data(), bytes.size(), *img, &error))
      {
        NativeLog("texture pack: %s: %s\n", Utf8(path).c_str(), error.c_str());
        return nullptr;
      }
      return img;
    }

    void LogPreloadDone(Pack &p)
    {
      // Under p.mutex.
      if (p.preload_logged || REXCVAR_GET(ao2_texture_pack_preload) == false)
      {
        return;
      }
      p.preload_logged = true;
      double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - p.start_time).count();
      NativeLog("texture pack: preloaded %zu of %zu files (%.0f MB) in %.1f s%s\n", p.preloaded, p.files.size(),
                p.preloaded_bytes / 1048576.0, seconds,
                p.next_preload < p.order.size() ? ", the cache is full: the rest is read when first shown" : "");
    }

    void Work(Pack &p)
    {
      std::unique_lock lock(p.mutex);
      for (;;)
      {
        uint64_t fp = 0;
        bool urgent = false;
        p.wake.wait(lock, [&] {
          return p.scanned && (!p.urgent.empty() || (!p.preload_stopped && p.next_preload < p.order.size()));
        });
        if (!p.urgent.empty())
        {
          fp = p.urgent.front();
          p.urgent.pop_front();
          urgent = true;
        }
        else
        {
          fp = p.order[p.next_preload++];
          CacheEntry &e = p.cache[fp];
          if (e.image || e.queued || p.unusable.count(fp))
          {
            continue;
          }
          e.queued = true;
        }
        const fs::path &path = p.files.at(fp); // `files` no longer changes
        ++p.busy;
        lock.unlock();
        auto read_start = std::chrono::steady_clock::now();
        std::shared_ptr<const DdsImage> img = ReadFile(path);
        double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - read_start).count();
        lock.lock();
        --p.busy;
        CacheEntry &e = p.cache[fp];
        e.queued = false;
        if (!img)
        {
          p.unusable.insert(fp);
          p.cache.erase(fp);
        }
        else
        {
          size_t bytes = img->data.size();
          if (!urgent && p.cached_bytes + bytes > p.budget)
          {
            // Full: what is left is read when the game first shows it.
            p.preload_stopped = true;
            p.cache.erase(fp);
          }
          else
          {
            e.image = std::move(img);
            e.bytes = bytes;
            e.keep = p.cached_bytes + bytes <= p.budget;
            if (e.keep)
            {
              p.cached_bytes += bytes;
            }
            if (urgent)
            {
              ++p.on_demand;
              NativeLog("texture pack: %s read on demand in %.1f ms (%s)\n", FingerprintName(fp).c_str(), ms,
                        Utf8(path.filename()).c_str());
            }
            else
            {
              ++p.preloaded;
              p.preloaded_bytes += bytes;
            }
          }
        }
        if ((p.preload_stopped || p.next_preload >= p.order.size()) && p.busy == 0 && p.urgent.empty())
        {
          LogPreloadDone(p);
        }
      }
    }

    Pack &StartedPack()
    {
      Pack &p = ThePack();
      std::call_once(p.started, [&] {
        p.start_time = std::chrono::steady_clock::now();
        p.budget = Budget();
        unsigned hw = std::thread::hardware_concurrency();
        p.workers = std::clamp(hw / 4, 2u, 4u);
        NativeLog("texture pack: reading in the background (%u threads), preload %s, cache up to %.0f MB\n", p.workers,
                  REXCVAR_GET(ao2_texture_pack_preload) ? "on" : "off", p.budget / 1048576.0);
        std::thread([&p] { Scan(p); }).detach();
        for (unsigned i = 0; i < p.workers; ++i)
        {
          std::thread([&p] { Work(p); }).detach();
        }
      });
      return p;
    }

    bool InPack(uint64_t fingerprint)
    {
      if (!PackEnabled())
      {
        return false;
      }
      Pack &p = StartedPack();
      std::unique_lock lock(p.mutex);
      p.scanned_cv.wait(lock, [&] { return p.scanned; });
      return p.files.count(fingerprint) != 0;
    }

    // ---- Dump writer ----

    struct Dumper
    {
      std::mutex mutex;
      std::condition_variable wake;
      std::deque<std::pair<uint64_t, std::vector<uint8_t>>> queue;
      std::unordered_map<uint64_t, uint32_t> dumped; // fingerprint -> largest width written
      fs::path folder;
      bool folder_ready = false, folder_failed = false;
      std::thread thread;
      size_t written = 0;

      void Run()
      {
        for (;;)
        {
          std::pair<uint64_t, std::vector<uint8_t>> job;
          {
            std::unique_lock lock(mutex);
            wake.wait(lock, [&] { return !queue.empty(); });
            job = std::move(queue.front());
            queue.pop_front();
          }
          Write(job.first, job.second);
        }
      }

      void Write(uint64_t fingerprint, const std::vector<uint8_t> &bytes)
      {
        if (!folder_ready)
        {
          if (folder_failed)
            return;
          std::error_code ec;
          folder = Folder(REXCVAR_GET(ao2_texture_dump_dir), L"texture_dump");
          fs::create_directories(folder, ec);
          if (!fs::is_directory(folder, ec))
          {
            NativeLog("texture dump: cannot create %s\n", Utf8(folder).c_str());
            folder_failed = true;
            return;
          }
          folder_ready = true;
          NativeLog("texture dump: writing to %s\n", Utf8(folder).c_str());
        }
        fs::path path = folder / (FingerprintName(fingerprint) + ".dds");
        fs::path temp = path;
        temp += ".part";
        {
          std::ofstream f(temp, std::ios::binary | std::ios::trunc);
          f.write(reinterpret_cast<const char *>(bytes.data()), std::streamsize(bytes.size()));
          if (!f)
          {
            NativeLog("texture dump: cannot write %s\n", Utf8(temp).c_str());
            return;
          }
        }
        std::error_code ec;
        fs::rename(temp, path, ec);
        if (ec)
        {
          fs::remove(temp, ec);
          return;
        }
        if ((++written & 255) == 0)
        {
          NativeLog("texture dump: %zu files written\n", written);
        }
      }
    };
    Dumper &TheDumper()
    {
      static Dumper *d = [] {
        auto *dumper = new Dumper; // lives until exit; the thread is detached
        dumper->thread = std::thread([dumper] { dumper->Run(); });
        dumper->thread.detach();
        return dumper;
      }();
      return *d;
    }

    const uint8_t *Physical(uint32_t address)
    {
      return rex::Runtime::instance()->memory()->TranslatePhysical(address);
    }
  } // namespace

  bool PackEnabled() { return REXCVAR_GET(ao2_texture_pack); }
  bool DumpEnabled() { return REXCVAR_GET(ao2_texture_dump); }

  uint64_t Fingerprint(const GuestTextureDesc &desc)
  {
    if ((desc.base_size && !IsGuestPhysicalReadable(desc.base_address, desc.base_size)) ||
        (desc.mip_size && !IsGuestPhysicalReadable(desc.mip_address, desc.mip_size)))
    {
      return 0;
    }
    return FingerprintFromData(desc, Physical(desc.base_address), Physical(desc.mip_address));
  }

  void Start()
  {
    if (PackEnabled())
    {
      StartedPack();
    }
  }

  std::shared_ptr<const DdsImage> Get(uint64_t fingerprint, bool &pending)
  {
    pending = false;
    Pack &p = StartedPack();
    std::lock_guard lock(p.mutex);
    if (!p.scanned)
    {
      // Still indexing (a moment after the start): ask again later.
      pending = true;
      return nullptr;
    }
    if (!p.files.count(fingerprint) || p.unusable.count(fingerprint))
    {
      return nullptr;
    }
    CacheEntry &e = p.cache[fingerprint];
    if (e.image)
    {
      std::shared_ptr<const DdsImage> img = e.image;
      if (!e.keep)
      {
        // Read past the cache's budget for this use only.
        p.cache.erase(fingerprint);
      }
      return img;
    }
    if (!e.queued)
    {
      e.queued = true;
      p.urgent.push_back(fingerprint);
      p.wake.notify_one();
    }
    pending = true;
    return nullptr;
  }

  void MarkUnusable(uint64_t fingerprint)
  {
    Pack &p = ThePack();
    std::lock_guard lock(p.mutex);
    p.unusable.insert(fingerprint);
    auto it = p.cache.find(fingerprint);
    if (it != p.cache.end())
    {
      if (it->second.keep)
      {
        p.cached_bytes -= it->second.bytes;
      }
      p.cache.erase(it);
    }
  }

  // ---- Level records ----

  namespace
  {
    struct LevelRecord
    {
      std::string level;
      std::unordered_set<uint64_t> known; // in the file(s) or appended
      std::vector<uint64_t> fresh;        // not written yet
      uint64_t uses_since_save = 0;
    };
    LevelRecord &TheRecord()
    {
      static LevelRecord r;
      return r;
    }

    std::string SafeFileName(const std::string &level)
    {
      std::string out;
      for (char c : level)
      {
        out += (std::isalnum(uint8_t(c)) || c == '_' || c == '-' || c == '.') ? c : '_';
      }
      return out.empty() ? std::string("_") : out;
    }

    fs::path RecordPath(const std::string &level)
    {
      return Folder(REXCVAR_GET(ao2_texture_levels_dir), L"texture_levels") / (SafeFileName(level) + ".txt");
    }

    void ReadRecord(const fs::path &path, std::vector<uint64_t> &order, std::unordered_set<uint64_t> &seen)
    {
      std::ifstream f(path);
      std::string line;
      while (std::getline(f, line))
      {
        uint64_t fp = ParseFingerprintName(line.substr(0, line.find_first_of(" \t\r")));
        if (fp && seen.insert(fp).second)
        {
          order.push_back(fp);
        }
      }
    }

    // Appends the record's fresh fingerprints to its file (a thread of its
    // own: the render thread does not wait for the disk).
    void SaveRecord(LevelRecord &r)
    {
      if (r.level.empty() || r.fresh.empty())
      {
        return;
      }
      std::string text;
      for (uint64_t fp : r.fresh)
      {
        text += FingerprintName(fp);
        text += '\n';
      }
      r.fresh.clear();
      std::thread([path = RecordPath(r.level), text = std::move(text)] {
        static std::mutex mutex;
        std::lock_guard lock(mutex);
        std::error_code ec;
        fs::create_directories(path.parent_path(), ec);
        std::ofstream f(path, std::ios::binary | std::ios::app);
        f.write(text.data(), std::streamsize(text.size()));
        if (!f)
        {
          NativeLog("texture pack: cannot write %s\n", Utf8(path).c_str());
        }
      }).detach();
    }
  } // namespace

  void Used(uint64_t fingerprint)
  {
    LevelRecord &r = TheRecord();
    if (r.level.empty())
    {
      return;
    }
    if (r.known.insert(fingerprint).second)
    {
      r.fresh.push_back(fingerprint);
    }
    // Now and then, so a crash or quitting loses little.
    if (++r.uses_since_save >= 2000 || r.fresh.size() >= 256)
    {
      r.uses_since_save = 0;
      SaveRecord(r);
    }
  }

  std::vector<uint64_t> EnterLevel(const std::string &level)
  {
    LevelRecord &r = TheRecord();
    SaveRecord(r);
    r = LevelRecord{};
    r.level = level;
    if (level.empty())
    {
      return {}; // between levels: nothing recorded
    }
    std::vector<uint64_t> order;
    ReadRecord(RecordPath(level), order, r.known);
    Pack &p = StartedPack();
    std::unique_lock lock(p.mutex);
    p.scanned_cv.wait(lock, [&] { return p.scanned; });
    lock.unlock();
    // A record the pack brings (levels\<level>.txt in its folder) adds to ours.
    std::unordered_set<uint64_t> seen_pack = r.known;
    ReadRecord(p.folder / "levels" / (SafeFileName(level) + ".txt"), order, seen_pack);
    std::vector<uint64_t> in_pack;
    for (uint64_t fp : order)
    {
      if (p.files.count(fp))
      {
        in_pack.push_back(fp);
      }
    }
    NativeLog("texture pack: level %s, %zu textures recorded, %zu of them in the pack%s\n", level.c_str(),
              order.size(), in_pack.size(), order.empty() ? " (first visit: recorded now)" : "");
    return in_pack;
  }

  void Dump(uint64_t fingerprint, const GuestTextureDesc &desc)
  {
    if (InPack(fingerprint))
    {
      return;
    }
    Dumper &d = TheDumper();
    uint32_t width = HostLevelWidth(desc, 0);
    {
      std::lock_guard lock(d.mutex);
      auto it = d.dumped.find(fingerprint);
      if (it != d.dumped.end() && it->second >= width)
        return;
      d.dumped[fingerprint] = width;
    }
    DdsImage img;
    if (!ConvertAllLevels(desc, Physical(desc.base_address), Physical(desc.mip_address), img))
    {
      return;
    }
    std::vector<uint8_t> bytes = SerializeDds(img);
    if (bytes.empty())
    {
      return;
    }
    {
      std::lock_guard lock(d.mutex);
      d.queue.emplace_back(fingerprint, std::move(bytes));
    }
    d.wake.notify_one();
  }
} // namespace ao2::gpu::texture_pack
