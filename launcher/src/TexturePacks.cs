// TexturePacks.cs - The texture packs the game can use (aot/docs/texture_packs.md):
// each subfolder of 'texture_packs' next to the game is one pack, and the
// 'textures' folder (where the first packs went) is one too. The setting
// "texture_pack" holds "0" (off), "1" (the 'textures' folder) or the name
// of a subfolder of 'texture_packs'.
// C# 5: built by the compiler that ships with Windows too (build.cmd).
using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Linq;

namespace AO2Launcher
{
    static class TexturePacks
    {
        public const string FolderName = "texture_packs";
        public const string LegacyFolderName = "textures";

        public sealed class Pack
        {
            public string Value; // the setting's value
            public string Name;  // as shown
            public string Dir;
            public int Files;    // .dds files, subfolders too
            public long Bytes;
        }

        // The folder of all the packs, next to the game's executable (null without the game).
        public static string Root(string gameExe)
        {
            return gameExe == null ? null : Path.Combine(Path.GetDirectoryName(gameExe), FolderName);
        }

        // The packs that hold at least one DDS file, by name.
        public static List<Pack> List(string gameExe)
        {
            var list = new List<Pack>();
            if (gameExe == null)
            {
                return list;
            }
            string dir = Path.GetDirectoryName(gameExe);
            Add(list, "1", LegacyFolderName, Path.Combine(dir, LegacyFolderName));
            try
            {
                string root = Path.Combine(dir, FolderName);
                if (Directory.Exists(root))
                {
                    foreach (string sub in Directory.GetDirectories(root).OrderBy(d => Path.GetFileName(d), StringComparer.OrdinalIgnoreCase))
                    {
                        string name = Path.GetFileName(sub);
                        // "0" and "1" mean off and the 'textures' folder.
                        if (name == "0" || name == "1")
                        {
                            continue;
                        }
                        Add(list, name, name, sub);
                    }
                }
            }
            catch
            {
            }
            return list;
        }

        static void Add(List<Pack> list, string value, string name, string dir)
        {
            var p = new Pack { Value = value, Name = name, Dir = dir };
            try
            {
                if (!Directory.Exists(dir))
                {
                    return;
                }
                foreach (string f in Directory.EnumerateFiles(dir, "*", SearchOption.AllDirectories))
                {
                    if (string.Equals(Path.GetExtension(f), ".dds", StringComparison.OrdinalIgnoreCase))
                    {
                        p.Files++;
                        try
                        {
                            p.Bytes += new FileInfo(f).Length;
                        }
                        catch
                        {
                        }
                    }
                }
            }
            catch
            {
            }
            if (p.Files > 0)
            {
                list.Add(p);
            }
        }

        // The game's ao2_texture_pack_dir for a setting other than "0" (relative to the game's folder).
        public static string DirArg(string value)
        {
            return value == "1" || string.IsNullOrEmpty(value) ? LegacyFolderName : Path.Combine(FolderName, value);
        }

        public static string Size(long bytes)
        {
            return bytes >= 1073741824L
                ? L.F("{0} GB", (bytes / 1073741824.0).ToString("0.0", CultureInfo.InvariantCulture))
                : L.F("{0} MB", Math.Max(1L, bytes / 1048576).ToString(CultureInfo.InvariantCulture));
        }
    }
}
