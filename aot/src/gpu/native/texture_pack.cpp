// texture_pack.cpp - Runtime side of texture packs (see texture_pack.h): the
// cvars, the index of the pack folder and the background dump writer.
#include "texture_pack.h"

#include <windows.h>

#include <cctype>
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

    // ---- Pack index ----

    struct Pack
    {
      std::once_flag scanned;
      fs::path folder;
      std::unordered_map<uint64_t, fs::path> files;
      std::mutex mutex; // unusable
      std::unordered_set<uint64_t> unusable;
    };
    Pack &ThePack()
    {
      static Pack pack;
      return pack;
    }

    void Scan(Pack &p)
    {
      p.folder = Folder(REXCVAR_GET(ao2_texture_pack_dir), L"textures");
      std::error_code ec;
      if (!fs::is_directory(p.folder, ec))
      {
        NativeLog("texture pack: folder %s not found, nothing replaced\n", Utf8(p.folder).c_str());
        return;
      }
      size_t duplicates = 0;
      for (fs::recursive_directory_iterator it(p.folder, fs::directory_options::skip_permission_denied, ec), end;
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
        if (!p.files.emplace(fp, path).second)
        {
          ++duplicates;
          NativeLog("texture pack: %s ignored, %s has the same fingerprint\n", Utf8(path).c_str(),
                    Utf8(p.files[fp]).c_str());
        }
      }
      NativeLog("texture pack: %zu textures in %s (%zu duplicates ignored)\n", p.files.size(),
                Utf8(p.folder).c_str(), duplicates);
    }

    Pack &ScannedPack()
    {
      Pack &p = ThePack();
      std::call_once(p.scanned, [&] { Scan(p); });
      return p;
    }

    bool InPack(uint64_t fingerprint)
    {
      if (!PackEnabled())
      {
        return false;
      }
      Pack &p = ScannedPack();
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

  bool Load(uint64_t fingerprint, DdsImage &out)
  {
    Pack &p = ScannedPack();
    auto it = p.files.find(fingerprint);
    if (it == p.files.end())
    {
      return false;
    }
    {
      std::lock_guard lock(p.mutex);
      if (p.unusable.count(fingerprint))
        return false;
    }
    std::ifstream f(it->second, std::ios::binary | std::ios::ate);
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
    std::string error = "cannot be read";
    if (bytes.empty() || !ParseDds(bytes.data(), bytes.size(), out, &error))
    {
      NativeLog("texture pack: %s: %s\n", Utf8(it->second).c_str(), error.c_str());
      MarkUnusable(fingerprint);
      return false;
    }
    return true;
  }

  void MarkUnusable(uint64_t fingerprint)
  {
    Pack &p = ThePack();
    std::lock_guard lock(p.mutex);
    p.unusable.insert(fingerprint);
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
