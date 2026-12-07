// Dead Space 2 (Xbox 360) - ReXGlue recompiled project.
//
// Built on the SDK app template (rex::ReXApp, src/ui/rex_app.cpp). The template
// already does what the diagnostic probe (tools/diagnostics/r1_4_launch_probe_v16.cpp)
// had to re-implement by hand:
//   * SDL audio            (rex_app.cpp:310; probe :1553, R1-15)
//   * default input stack  (rex_app.cpp:311; probe :1570-1572, R1-19)
//   * GPU plugin load      (rex_app.cpp:317; probe :1584)
//   * cvar::Init + ApplyEnvironment, with replay for plugin cvars registered late
//                          (windowed_app_main_sdl.cpp:40-41; probe :1442 + :1595, R1-24)
//   * persistent shader storage (rex_app.cpp:460-465; probe :1831-1845, R1-27)
//   * persistent user data (user folder / --user_data_root; probe R1_27_USER_ROOT)
//   * window close -> TerminateTitle + exit (rex_app.cpp:498-512; probe :560, :1668, R1-31)
//
// What the template does NOT do, and this file adds:
//   1. Defaults gpu_plugin=xenos and mnk_mode=true (the template's gpu_plugin default is
//      empty = no GPU; the launcher always set REX_MNK_MODE=true, r1_4_launch_v24.py:1007),
//      V-Sync'd presentation and a persistent Vulkan pipeline cache.
//      Command line, REX_<FLAG> env and ds2.toml still win.
//   2. Mounts the retail disc image with the SDK's DiscImageDevice at \Device\Cdrom0 and
//      points game: and d: at it (probe :1693-1712, R1-6). The template only mounts a host
//      folder.
#pragma once

#include <rex/cvar.h>
#include <rex/filesystem.h>
#include <rex/filesystem/devices/disc_image_device.h>
#include <rex/filesystem/devices/host_path_device.h>
#include <rex/filesystem/vfs.h>
#include <rex/logging.h>
#include <rex/rex_app.h>
#include <rex/runtime.h>
#include <rex/system.h>
#include <rex/ui/keybinds.h>
#include "ds2_startup_provenance.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>
#if defined(DS2_TARGET_TU2)
#include "ds2_disc_swap.h"
#endif

REXCVAR_DEFINE_STRING(ds2_iso, "", "DS2",
                      "Boot disc ISO or extracted disc folder. Empty: the first *.iso next to the "
                      "executable or in game_data_root; with none, game_data_root is used as an "
                      "extracted disc folder.");

class Ds2App : public rex::ReXApp {
 public:
  using rex::ReXApp::ReXApp;

  static std::unique_ptr<rex::ui::WindowedApp> Create(rex::ui::WindowedAppContext& ctx) {
    return std::unique_ptr<Ds2App>(new Ds2App(ctx, "ds2", PPCImageConfig));
  }

 protected:
  // Same CVar-backed host binding API as ReXApp's F4 overlay (rex_app.cpp:412).
  // RequestClose follows the normal close-button/Alt+F4 path (window.h:194).
  void OnCreateDialogs(rex::ui::ImGuiDrawer*) override {
    rex::ui::RegisterBind("bind_exit_game", "F10", "Exit game (same as Alt+F4)", [this] {
      REXLOG_INFO("DS2_EXIT_SHORTCUT requested");
      window()->RequestClose();
    });
  }

  // game_data_root must be a folder holding default.xex: ConstructRuntime checks
  // game_data_root/default.xex before loading (rex_app.cpp:265-284). tools/build.py stages
  // the user's XEX into <exe>/game/, which is the default here.
  void OnConfigurePaths(rex::PathConfig& paths) override {
    if (!paths.game_data_root.empty()) return;
    std::error_code ec;
    auto staged = rex::filesystem::GetExecutableFolder() / "game";
    if (std::filesystem::is_directory(staged, ec)) paths.game_data_root = staged;
  }

  // After ds2.toml is loaded and before SetupPresentation reads gpu_plugin.
  void OnPostInitLogging() override {
    ds2::provenance::LogFlag("before_ds2_default", "gpu_plugin");
    DefaultFlag("gpu_plugin", "xenos");
    ds2::provenance::LogFlag("after_ds2_default", "gpu_plugin");
    ds2::provenance::LogFlag("before_ds2_default", "mnk_mode");
    DefaultFlag("mnk_mode", "true");
    ds2::provenance::LogFlag("after_ds2_default", "mnk_mode");
    // The SDK's swapchain prefers IMMEDIATE (no V-Sync), which tears; vsync=true only paces
    // the guest. Off here, the presenter falls back to MAILBOX or FIFO.
    ds2::provenance::LogFlag("before_ds2_default", "vulkan_allow_present_mode_immediate");
    DefaultFlag("vulkan_allow_present_mode_immediate", "false");
    ds2::provenance::LogFlag("after_ds2_default", "vulkan_allow_present_mode_immediate");
    // Keep compiled pipelines between runs (sdk/rexglue_ds2.patch, P4), so a shader only
    // stutters the first time it is seen. That cvar lives in the GPU plugin, registered after
    // this hook, so it is seeded through REX_<FLAG>, which the registry reads at registration.
    // Override it with --p4_vk_pipeline_cache_path or that env var; ds2.toml ranks below env.
    if (!cache_root().empty() && !std::getenv("REX_P4_VK_PIPELINE_CACHE_PATH")) {
      auto value = (cache_root() / "vk_pipelines.bin").string();
      p4_cache_seeded_ = _putenv_s("REX_P4_VK_PIPELINE_CACHE_PATH", value.c_str()) == 0;
    }
  }

  // Runs after Runtime::Setup (VFS exists) and before LoadXexImage.
  void OnLoadXexImage(std::string& xex_image) override {
    ds2::provenance::Dump(p4_cache_seeded_);
    auto disc_path = FindDisc();
    if (disc_path.empty()) {
      REXLOG_INFO("ds2: no disc image; using game_data_root {} as the disc",
                  game_data_root().string());
      return;
    }
#if defined(DS2_TARGET_TU2)
    try {
      ds2::disc_swap::Prepare(*runtime(), disc_path, game_data_root());
    } catch (const std::exception& error) {
      Fail(error.what());
    }
#else
    auto* vfs = runtime()->file_system();
    constexpr const char* kCdrom = "\\Device\\Cdrom0";
    auto disc = std::make_unique<rex::filesystem::DiscImageDevice>(kCdrom, disc_path);
    if (!disc->Initialize() || !vfs->RegisterDevice(std::move(disc))) {
      Fail("Failed to mount disc image: " + disc_path.string());
    }
    // Same VFS as the probe: only the disc. SetupVfs mounted game_data_root (the staged XEX
    // folder) at Partition1 and a NullDevice at Harddisk0; the probe ran with neither.
    vfs->UnregisterSymbolicLink("game:");
    vfs->UnregisterSymbolicLink("d:");
    vfs->UnregisterDevice("\\Device\\Harddisk0\\Partition1");
    vfs->UnregisterDevice("\\Device\\Harddisk0");
    vfs->RegisterSymbolicLink("game:", kCdrom);
    vfs->RegisterSymbolicLink("d:", kCdrom);
    std::error_code ec;
    const bool tu = std::filesystem::is_regular_file(game_data_root() / "default.xexp", ec);
    // Base build (src/): a title-update patch would be applied to the image while the recompiled code
    // stays pre-patch. Refuse it.
    if (tu) {
      Fail("game\\default.xexp found: this build is the unpatched (base) recomp and cannot run a title "
           "update. Remove default.xexp, or build the TU2 target (docs/BUILDING.md).");
    }
    REXLOG_INFO("ds2: mounted {} at {} (game:, d:); loading {}", disc_path.string(), kCdrom, xex_image);
#endif
  }

#if defined(DS2_TARGET_TU2)
  void OnPreLaunchModule() override {
    try { ds2::disc_swap::RegisterImport(*runtime()); }
    catch (const std::exception& error) { Fail(error.what()); }
  }
#endif

 private:
  bool p4_cache_seeded_ = false;
  static void DefaultFlag(const char* name, const char* value) {
    if (!rex::cvar::GetFlagInfo(name) || rex::cvar::GetFlagSource(name) != rex::cvar::Source::kDefault) return;
    rex::cvar::SetFlagByName(name, value);
  }

  [[noreturn]] static void Fail(const std::string& msg) {
    REXLOG_ERROR("{}", msg);
    rex::ShowSimpleMessageBox(rex::SimpleMessageBoxType::Error, msg);
    rex::FlushLogging();
    std::_Exit(1);
  }

  std::filesystem::path FindDisc() const {
    std::string flag = REXCVAR_GET(ds2_iso);
    if (!flag.empty()) {
      std::filesystem::path p = flag;
      std::error_code ec;
      const auto status = std::filesystem::status(p, ec);
#if defined(DS2_TARGET_TU2)
      if (std::filesystem::is_directory(status)) return p;
#endif
      if (std::filesystem::is_regular_file(status)) return p;
      Fail("--ds2_iso must point to a disc image or extracted disc folder: " + flag);
    }
    for (const auto& dir : {rex::filesystem::GetExecutableFolder(), game_data_root()}) {
      std::error_code ec;
      if (dir.empty() || !std::filesystem::is_directory(dir, ec)) continue;
      std::vector<std::filesystem::path> isos;
      for (const auto& e : std::filesystem::directory_iterator(dir, ec)) {
        auto ext = e.path().extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(),
                       [](unsigned char c) { return char(std::tolower(c)); });
        if (ext == ".iso" && e.is_regular_file(ec)) isos.push_back(e.path());
      }
      if (!isos.empty()) {
        std::sort(isos.begin(), isos.end());
        return isos.front();
      }
    }
    return {};
  }
};
