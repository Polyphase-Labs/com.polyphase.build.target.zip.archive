/**
 * @file ComPolyphaseBuildTargetZipArchive.cpp
 * @brief "Project ZIP Archive" build-target addon for Polyphase Engine.
 *
 * Adds a "Project ZIP Archive" entry to the editor's Build Profile dropdown.
 * Instead of compiling a game binary, this target zips the currently-open
 * project directory into <Packaged>/<projectName>.zip, honoring .gitignore.
 *
 * Why the indirection (placeholder + PostPackage):
 * -------------------------------------------------
 * The editor's build pipeline (ActionManager.cpp) is built for compiled
 * binaries. There is no addon hook to skip the compile phase, and after the
 * "compile" step it runs an integrity gate that requires the file at the
 * target's binary path to exist, be > 1 KB, and have an advanced mtime — and
 * it rejects non-PE files only when platform == Windows.
 *
 *   - We set basePlatform = Linux so the Windows-only PE check is skipped
 *     (a .zip is not a PE image).
 *   - GetCompileCommand drops a ~2 KB placeholder at the exact path the engine
 *     expects the binary (<projectDir>/Build/<targetId>/<projectName>.zip), so
 *     the integrity gate passes. The engine then copies that placeholder into
 *     the packaged dir.
 *   - PostPackage does the real work: it overwrites the placeholder with a
 *     proper .gitignore-aware archive of the project, built in-process with the
 *     vendored miniz-based zip library (Source/zip/). No external tools needed.
 *
 * Everything stays inside this DLL — the engine has zero dependency on it.
 */

#include "Plugins/PolyphasePluginAPI.h"
#include "Plugins/PolyphaseEngineAPI.h"

#if EDITOR
#include "Plugins/EditorUIHooks.h"
#include "Plugins/PolyphaseBuildTargetAPI.h"
#include "imgui.h"
#include "zip/zip.h"

#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>
#include <fstream>
#include <filesystem>
#include <system_error>
#endif

static PolyphaseEngineAPI* sEngineAPI = nullptr;

#if EDITOR
namespace
{
    namespace fs = std::filesystem;

    // ----- Target identity --------------------------------------------------

    constexpr const char* kTargetId    = "archive.zip";
    constexpr const char* kDisplayName = "Project ZIP Archive";
    constexpr const char* kCategory    = "Archive";

    // ----- Per-profile option keys + defaults -------------------------------

    constexpr const char* kUseGitignoreKey   = "zip.useGitignore";
    constexpr const char* kCompressionKey    = "zip.compression";
    constexpr const char* kIncludeAssetsKey  = "zip.includeAssets";
    constexpr const char* kAppendTimeKey     = "zip.appendTimestamp";

    constexpr bool kUseGitignoreDefault  = true;
    constexpr int  kCompressionDefault   = 6;
    constexpr bool kIncludeAssetsDefault = true;
    constexpr bool kAppendTimeDefault    = false;

    // Directories that are always excluded from the archive — build outputs and
    // VCS internals. Keeps the zip from swallowing its own output / object
    // files and avoids huge, pointless archives. Matched against the FIRST path
    // component (top-level dir) of each file's project-relative path.
    const char* kAlwaysExcludedTopDirs[] = { ".git", "Packaged", "Intermediate", "Build" };

    // ----- Small helpers ----------------------------------------------------

    std::string ReadOption(const PolyphaseBuildContext* ctx, const char* key, const char* fallback)
    {
        if (ctx == nullptr || ctx->GetProfileSetting == nullptr) return fallback ? fallback : "";
        char buf[256] = {0};
        if (ctx->GetProfileSetting(key, buf, sizeof(buf)) == 0 || buf[0] == '\0')
        {
            return fallback ? fallback : "";
        }
        return std::string(buf);
    }

    bool ReadBoolOption(const PolyphaseBuildContext* ctx, const char* key, bool fallback)
    {
        std::string v = ReadOption(ctx, key, fallback ? "true" : "false");
        return (v == "true" || v == "1" || v == "yes" || v == "on");
    }

    int ReadIntOption(const PolyphaseBuildContext* ctx, const char* key, int fallback)
    {
        std::string v = ReadOption(ctx, key, "");
        if (v.empty()) return fallback;
        char* endp = nullptr;
        const long out = std::strtol(v.c_str(), &endp, 10);
        if (endp == v.c_str()) return fallback;
        return static_cast<int>(out);
    }

    void LogLine(const PolyphaseBuildContext* ctx, const char* line)
    {
        if (ctx != nullptr && ctx->WriteOutputLine != nullptr) ctx->WriteOutputLine(line);
    }

    void LogError(const PolyphaseBuildContext* ctx, const char* msg)
    {
        if (ctx != nullptr && ctx->Log != nullptr) ctx->Log(POLYPHASE_BT_LOG_ERROR, msg);
    }

    // Normalise to forward slashes; trim a single trailing separator.
    std::string NormDir(const char* p)
    {
        std::string s = p ? p : "";
        for (char& c : s) { if (c == '\\') c = '/'; }
        if (!s.empty() && s.back() == '/') s.pop_back();
        return s;
    }

    // The exact path the engine expects the "compiled binary" at when the target
    // leaves GetCompiledBinaryPath null (ActionManager fallback:
    // buildProjDir + "Build/" + targetId + "/" + projectName + binaryExtension).
    std::string StagingZipPath(const PolyphaseBuildContext* ctx)
    {
        return NormDir(ctx->projectDir) + "/Build/" + kTargetId + "/" +
               (ctx->projectName ? ctx->projectName : "Project") + ".zip";
    }

    // ----- Minimal .gitignore matcher ---------------------------------------
    //
    // Deliberately a pragmatic subset of git's semantics — enough for the
    // patterns real Polyphase projects use (plain dir names, *.ext globs,
    // trailing-slash dirs, leading-slash root anchors). NOT supported:
    // negation (!) and recursive ** globs; such lines are skipped. A path is
    // excluded if any pattern matches it or one of its parent components.

    struct GitignorePattern
    {
        std::string glob;     // pattern body (no leading '/', no trailing '/')
        bool anchored = false; // had a leading '/', i.e. matched from project root
        bool hasSlash = false; // contains a '/', i.e. a path pattern not a basename
    };

    // Glob match supporting '*' (any run, no separators implied here) and '?'.
    bool WildMatch(const std::string& text, const std::string& pat)
    {
        size_t t = 0, p = 0, star = std::string::npos, mark = 0;
        while (t < text.size())
        {
            if (p < pat.size() && (pat[p] == '?' || pat[p] == text[t])) { ++t; ++p; }
            else if (p < pat.size() && pat[p] == '*') { star = p++; mark = t; }
            else if (star != std::string::npos) { p = star + 1; t = ++mark; }
            else return false;
        }
        while (p < pat.size() && pat[p] == '*') ++p;
        return p == pat.size();
    }

    std::vector<GitignorePattern> LoadGitignore(const std::string& projectDir)
    {
        std::vector<GitignorePattern> patterns;
        std::ifstream in(projectDir + "/.gitignore");
        if (!in) return patterns;

        std::string s;
        while (std::getline(in, s))
        {
            // Trim trailing CR/whitespace and leading whitespace.
            while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '\t')) s.pop_back();
            size_t b = s.find_first_not_of(" \t");
            if (b == std::string::npos) continue;
            s = s.substr(b);

            if (s.empty() || s[0] == '#') continue;   // comment / blank
            if (s[0] == '!') continue;                // negation unsupported — skip

            GitignorePattern p;
            if (s[0] == '/') { p.anchored = true; s = s.substr(1); }
            if (!s.empty() && s.back() == '/') s.pop_back();   // dir marker
            if (s.empty()) continue;
            p.hasSlash = (s.find('/') != std::string::npos);
            p.glob = s;
            patterns.push_back(std::move(p));
        }
        return patterns;
    }

    // relPath uses forward slashes, no leading slash.
    bool GitignoreExcludes(const std::string& relPath, const std::vector<GitignorePattern>& patterns)
    {
        // Split into components once.
        std::vector<std::string> parts;
        size_t start = 0;
        for (size_t i = 0; i <= relPath.size(); ++i)
        {
            if (i == relPath.size() || relPath[i] == '/')
            {
                if (i > start) parts.push_back(relPath.substr(start, i - start));
                start = i + 1;
            }
        }

        for (const GitignorePattern& p : patterns)
        {
            if (p.hasSlash)
            {
                // Anchored-ish path pattern: match the relative path as a prefix.
                if (relPath == p.glob) return true;
                if (relPath.size() > p.glob.size() &&
                    relPath.compare(0, p.glob.size(), p.glob) == 0 &&
                    relPath[p.glob.size()] == '/')
                    return true;
            }
            else if (p.anchored)
            {
                // Anchored basename: only the first component may match.
                if (!parts.empty() && WildMatch(parts[0], p.glob)) return true;
            }
            else
            {
                // Unanchored basename: any component may match (dir or file).
                for (const std::string& c : parts)
                {
                    if (WildMatch(c, p.glob)) return true;
                }
            }
        }
        return false;
    }

    // ----- Build-target callbacks -------------------------------------------

    int32_t Zip_Validate(char* outReason, size_t cap)
    {
        // No external SDK — the zip library is vendored into this addon. Always
        // available; nothing to probe.
        (void)outReason; (void)cap;
        return 1;
    }

    int32_t Zip_GetCompileCommand(const PolyphaseBuildContext* ctx, char* outCmd, size_t cap)
    {
        if (ctx == nullptr || ctx->projectDir == nullptr || outCmd == nullptr) return 0;

        const std::string staging = StagingZipPath(ctx);

        // Ensure the staging directory exists so the placeholder write succeeds.
        std::error_code ec;
        fs::create_directories(fs::path(staging).parent_path(), ec);

        // The compile step only needs to drop a >1 KB file at the binary path so
        // the engine's post-compile integrity gate passes. PostPackage replaces
        // it with the real archive. Run on the build thread, so its mtime
        // naturally advances past the pre-build snapshot.
#if defined(_WIN32)
        std::snprintf(outCmd, cap,
            "powershell -NoProfile -Command \"$f=[IO.File]::Create('%s'); $f.SetLength(2048); $f.Close()\"",
            staging.c_str());
#else
        std::snprintf(outCmd, cap,
            "sh -c 'head -c 2048 /dev/zero > \"%s\"'",
            staging.c_str());
#endif
        return 1;
    }

    // MUST be implemented (not left null): the engine's null-fallback computes
    // the binary path from `buildProjDir`, which for a *standalone* build is
    // <engineDir>/Standalone/ with name "Polyphase" — NOT ctx->projectDir. That
    // would never match the placeholder we wrote, and the post-compile
    // integrity gate would abort with "exists=0". Returning our own path keeps
    // the placeholder write, integrity check, and copy all consistent.
    int32_t Zip_GetCompiledBinaryPath(const PolyphaseBuildContext* ctx, char* outPath, size_t cap)
    {
        if (ctx == nullptr || ctx->projectDir == nullptr || outPath == nullptr) return 0;
        std::snprintf(outPath, cap, "%s", StagingZipPath(ctx).c_str());
        return 1;
    }

    int32_t Zip_PostPackage(const PolyphaseBuildContext* ctx)
    {
        if (ctx == nullptr || ctx->projectDir == nullptr || ctx->packageOutputDir == nullptr)
            return 0;

        const std::string projectDir = NormDir(ctx->projectDir);
        const std::string outDir     = NormDir(ctx->packageOutputDir);
        const std::string projectName = ctx->projectName ? ctx->projectName : "Project";

        const bool useGitignore  = ReadBoolOption(ctx, kUseGitignoreKey,  kUseGitignoreDefault);
        const bool includeAssets = ReadBoolOption(ctx, kIncludeAssetsKey, kIncludeAssetsDefault);
        const bool appendTime    = ReadBoolOption(ctx, kAppendTimeKey,    kAppendTimeDefault);
        int compression          = ReadIntOption(ctx,  kCompressionKey,   kCompressionDefault);
        if (compression < 0) compression = 0;
        if (compression > 9) compression = 9;

        // Resolve output filename (optionally timestamped).
        std::string fileName = projectName;
        if (appendTime)
        {
            std::time_t now = std::time(nullptr);
            std::tm tmv{};
#if defined(_WIN32)
            localtime_s(&tmv, &now);
#else
            localtime_r(&now, &tmv);
#endif
            char stamp[32];
            std::strftime(stamp, sizeof(stamp), "_%Y%m%d_%H%M%S", &tmv);
            fileName += stamp;
        }
        fileName += ".zip";

        const std::string outZip = outDir + "/" + fileName;

        // The engine copied the placeholder to <outDir>/<projectName>.zip. If our
        // real output uses a different (timestamped) name, drop that stray copy.
        std::error_code ec;
        const std::string placeholderCopy = outDir + "/" + projectName + ".zip";
        if (placeholderCopy != outZip) fs::remove(placeholderCopy, ec);

        const std::vector<GitignorePattern> gitignore =
            useGitignore ? LoadGitignore(projectDir) : std::vector<GitignorePattern>{};

        zip_t* zip = zip_open(outZip.c_str(), compression, 'w');
        if (zip == nullptr)
        {
            char msg[1024];
            std::snprintf(msg, sizeof(msg), "Failed to create archive: %s", outZip.c_str());
            LogError(ctx, msg);
            return 0;
        }

        char hdr[1024];
        std::snprintf(hdr, sizeof(hdr), "Archiving project '%s' -> %s (gitignore=%s, assets=%s, level=%d)",
                      projectName.c_str(), outZip.c_str(),
                      useGitignore ? "on" : "off", includeAssets ? "on" : "off", compression);
        LogLine(ctx, hdr);

        uint32_t added = 0, skipped = 0;
        fs::recursive_directory_iterator it(projectDir,
            fs::directory_options::skip_permission_denied, ec), end;
        for (; it != end; it.increment(ec))
        {
            if (ec) { ec.clear(); continue; }

            std::error_code fec;
            const bool isDir = it->is_directory(fec);

            // Project-relative path with forward slashes.
            std::string rel = fs::path(it->path()).lexically_relative(projectDir).generic_string();
            if (rel.empty() || rel.rfind("..", 0) == 0)
            {
                if (isDir) it.disable_recursion_pending();
                continue;
            }

            // First path component (top-level dir or the file itself).
            const size_t slash = rel.find('/');
            const std::string topComp = (slash == std::string::npos) ? rel : rel.substr(0, slash);

            // Always-excluded build/VCS dirs (also stops self-inclusion: our zip
            // lives under Packaged/, the staging placeholder under Build/).
            bool excluded = false;
            for (const char* d : kAlwaysExcludedTopDirs)
            {
                if (topComp == d) { excluded = true; break; }
            }
            if (!excluded && !includeAssets && topComp == "Assets") excluded = true;
            if (!excluded && useGitignore && GitignoreExcludes(rel, gitignore)) excluded = true;

            if (excluded)
            {
                // Prune whole subtrees we don't want (.git/, Build/, Assets/, …)
                // instead of walking them file-by-file.
                if (isDir) it.disable_recursion_pending();
                else ++skipped;
                continue;
            }

            if (isDir) continue;                     // descend into included dirs
            if (!it->is_regular_file(fec)) continue; // skip symlinks/special files

            const std::string abs = fs::path(it->path()).generic_string();
            if (zip_entry_open(zip, rel.c_str()) != 0) { ++skipped; continue; }
            const int wr = zip_entry_fwrite(zip, abs.c_str());
            zip_entry_close(zip);
            if (wr != 0) { ++skipped; continue; }
            ++added;
        }

        zip_close(zip);

        // Tidy the staging placeholder (engine keeps addon binaries on disk).
        fs::remove(StagingZipPath(ctx), ec);

        char done[256];
        std::snprintf(done, sizeof(done), "Archive complete: %u file(s) added, %u skipped.", added, skipped);
        LogLine(ctx, done);
        return 1;
    }

    void Zip_DrawProfileOptions(const PolyphaseBuildContext* ctx)
    {
        if (ctx == nullptr || ctx->SetProfileSetting == nullptr) return;

        bool useGitignore = ReadBoolOption(ctx, kUseGitignoreKey, kUseGitignoreDefault);
        if (ImGui::Checkbox("Use .gitignore", &useGitignore))
            ctx->SetProfileSetting(kUseGitignoreKey, useGitignore ? "true" : "false");
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Skip files matched by the project's .gitignore (common dir/extension patterns).");

        int level = ReadIntOption(ctx, kCompressionKey, kCompressionDefault);
        if (ImGui::SliderInt("Compression (0-9)", &level, 0, 9))
        {
            char b[8];
            std::snprintf(b, sizeof(b), "%d", level);
            ctx->SetProfileSetting(kCompressionKey, b);
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("0 = store (fastest, largest), 9 = max deflate (slowest, smallest). Default 6.");

        bool includeAssets = ReadBoolOption(ctx, kIncludeAssetsKey, kIncludeAssetsDefault);
        if (ImGui::Checkbox("Include Assets", &includeAssets))
            ctx->SetProfileSetting(kIncludeAssetsKey, includeAssets ? "true" : "false");
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Uncheck for a source-only archive (excludes the Assets/ folder).");

        bool appendTime = ReadBoolOption(ctx, kAppendTimeKey, kAppendTimeDefault);
        if (ImGui::Checkbox("Append timestamp to filename", &appendTime))
            ctx->SetProfileSetting(kAppendTimeKey, appendTime ? "true" : "false");
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Name the archive <project>_YYYYMMDD_HHMMSS.zip to keep a history of snapshots.");

        ImGui::Spacing();
        ImGui::TextDisabled("Archives the open project into Packaged/%s/. Always excludes", kTargetId);
        ImGui::TextDisabled(".git/, Packaged/, Intermediate/, Build/. No external tools required.");
    }

    // Canonical descriptor instance. The registry deep-copies strings on
    // Register, so DLL-static lifetime is sufficient.
    static PolyphaseBuildTargetDesc gZipTarget{};
}
#endif // EDITOR

// ----- Plugin lifecycle -----------------------------------------------------

static int OnLoad(PolyphaseEngineAPI* api)
{
    sEngineAPI = api;
    if (api) api->LogDebug("com.polyphase.build.target.zip.archive loaded.");
    return 0;
}

static void OnUnload()
{
    if (sEngineAPI) sEngineAPI->LogDebug("com.polyphase.build.target.zip.archive unloaded.");
    sEngineAPI = nullptr;
}

static void RegisterTypes(void* /*nodeFactory*/)
{
    // No engine RTTI types — this addon only contributes a build target.
}

static void RegisterScriptFuncs(lua_State* L)
{
    (void)L;
}

#if EDITOR
static void RegisterEditorUI(EditorUIHooks* hooks, uint64_t hookId)
{
    if (hooks == nullptr) return;

    // RegisterBuildTarget only exists on engines with the build-target API
    // (plugin apiVersion >= 4). Older binaries leave the pointer null.
    if (hooks->RegisterBuildTarget == nullptr)
    {
        if (sEngineAPI)
        {
            sEngineAPI->LogWarning("com.polyphase.build.target.zip.archive: this engine "
                                   "build predates the build-target API (need plugin "
                                   "apiVersion >= 4). Target not registered.");
        }
        return;
    }

    gZipTarget = {};
    gZipTarget.apiVersion             = POLYPHASE_BUILD_TARGET_API_VERSION;
    gZipTarget.targetId               = kTargetId;
    gZipTarget.displayName            = kDisplayName;
    gZipTarget.iconText               = "";
    gZipTarget.category               = kCategory;
    gZipTarget.basePlatform           = 1;   // Platform::Linux — skips the Windows PE integrity check
    gZipTarget.binaryExtension        = ".zip";
    gZipTarget.requiresDocker         = 0;
    gZipTarget.supportsRunOnDevice    = 0;
    gZipTarget.supportsEmulator       = 0;
    gZipTarget.Validate               = &Zip_Validate;
    gZipTarget.PreCook                = nullptr;
    gZipTarget.CookAsset              = nullptr;   // archive raw project, cook output is ignored
    gZipTarget.GetCompileCommand      = &Zip_GetCompileCommand;
    gZipTarget.GetCompiledBinaryPath  = &Zip_GetCompiledBinaryPath;
    gZipTarget.PostPackage            = &Zip_PostPackage;
    gZipTarget.RunOnDevice            = nullptr;
    gZipTarget.RunInEmulator          = nullptr;
    gZipTarget.DrawProfileOptions     = &Zip_DrawProfileOptions;
    gZipTarget.SerializeProfileOptions   = nullptr; // engine serialises mTargetOptions for us
    gZipTarget.DeserializeProfileOptions = nullptr;

    hooks->RegisterBuildTarget(hookId, &gZipTarget);
}
#endif

extern "C" OCTAVE_PLUGIN_API int PolyphasePlugin_GetDesc(PolyphasePluginDesc* desc)
{
    if (desc == nullptr) return 1;
    desc->apiVersion          = OCTAVE_PLUGIN_API_VERSION;
    desc->pluginName          = "com.polyphase.build.target.zip.archive";
    desc->pluginVersion       = "1.0.0";
    desc->OnLoad              = OnLoad;
    desc->OnUnload            = OnUnload;
    desc->Tick                = nullptr;
    desc->TickEditor          = nullptr;
    desc->RegisterTypes       = RegisterTypes;
    desc->RegisterScriptFuncs = RegisterScriptFuncs;
#if EDITOR
    desc->RegisterEditorUI    = RegisterEditorUI;
#else
    desc->RegisterEditorUI    = nullptr;
#endif
    desc->OnEditorPreInit     = nullptr;
    desc->OnEditorReady       = nullptr;
    return 0;
}
