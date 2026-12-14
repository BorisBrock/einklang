#include <algorithm>
#include <condition_variable>
#include <format>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <saucer/smartview.hpp>
#include <saucer/embedded/all.hpp>
#ifdef _WIN32
#  include <windows.h>
#  include <shellapi.h> // ShellExecuteW; excluded by WIN32_LEAN_AND_MEAN
#  include <dwmapi.h>   // DwmSetWindowAttribute (dark title bar)
// Provide the win32 stable_natives<window> specialization without including
// webview2.hpp, which would drag in the WebView2 SDK header (not in our path).
// module.hpp (pulled in by smartview.hpp) declares the base template.
namespace saucer { template <> struct stable_natives<window> { HWND hwnd; }; }
#else
#  include <unistd.h>
// Only the stable natives' pointer and one GIO call are needed, so declare
// them here rather than pulling in the GTK/libadwaita headers.
using AdwApplication = struct _AdwApplication;
namespace saucer { template <> struct stable_natives<application> { AdwApplication* application; }; }
extern "C" void g_application_set_flags(void* application, int flags);
constexpr int kGApplicationNonUnique = 1 << 5; // G_APPLICATION_NON_UNIQUE
#endif
#include "JsUtils.h"
#include "WebUI.h"
#include "WebViewModel.h"
#include "../../common/Base64.h"
#include "../../common/ChatMessage.h"
#include "../Configuration/ConfigManager.h"


WebUI::WebUI(WebViewModel& viewModel, ConfigManager& configManager)
  : mViewModel(viewModel), mConfigManager(configManager)
{
}

int WebUI::Run()
{
  auto start = [this](saucer::application *app) -> coco::stray {
    auto window = saucer::window::create(app).value();
    auto webview = saucer::smartview::create({.window = window});

    mExecuteJs = [&webview](const std::string& js) { webview->saucer::webview::execute(js); };

    window->set_title("Einklang " EINKLANG_VERSION_STRING);
    {
      auto& cfg = mConfigManager.Get();
      window->set_min_size({ClientConfig::kMinWindowWidth, ClientConfig::kMinWindowHeight});
      window->set_size({cfg.windowWidth, cfg.windowHeight});
      if (cfg.windowMaximized)
        window->set_maximized(true);
    }
#ifdef _WIN32
    // Apply the embedded .ico resource (ID 1) to the window title bar and
    // taskbar button.  We load both the large (32×32) and small (16×16)
    // variants so every DPI context gets the right size.
    {
      auto *const hwnd = window->native<true>().hwnd;
      auto loadIco = [](int cx, int cy) -> HICON {
        return static_cast<HICON>(
          LoadImage(GetModuleHandle(nullptr), MAKEINTRESOURCE(1),
                    IMAGE_ICON, cx, cy, LR_DEFAULTCOLOR));
      };
      if (auto* hBig = loadIco(GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON)))
        SendMessage(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(hBig));
      if (auto* hSmall = loadIco(GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON)))
        SendMessage(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(hSmall));
    }

    // Windows draws a light title bar unless asked otherwise.  Its mode follows
    // the app theme: theme.js calls set_dark_title_bar() whenever a theme is
    // applied.  Start dark (the default theme) so the window doesn't flash.
    {
      auto *const hwnd = window->native<true>().hwnd;
      auto setDarkTitleBar = [hwnd](bool dark) {
        // DWMWA_USE_IMMERSIVE_DARK_MODE; spelled out for older SDK headers.
        constexpr DWORD kUseImmersiveDarkMode = 20;
        const BOOL value = dark ? TRUE : FALSE;
        DwmSetWindowAttribute(hwnd, kUseImmersiveDarkMode, &value, sizeof(value));
      };
      setDarkTitleBar(true);
      webview->expose("set_dark_title_bar", setDarkTitleBar);
    }
#endif

    // Track the restored window size so we can persist it on close.  Sizes
    // reported while minimized (0×0 on Windows) or maximized (the screen size)
    // are skipped, so un-maximizing after the next start restores this size.
    saucer::size currentSize = window->size();
    window->on<saucer::window::event::resize>([&window, &currentSize](int w, int h) {
      if (w <= 0 || h <= 0 || window->minimized() || window->maximized()) return;
      currentSize = {w, h};
    });
    window->on<saucer::window::event::closed>([this, &window, &currentSize]() {
      auto& cfg = mConfigManager.Get();
      cfg.windowWidth     = currentSize.w;
      cfg.windowHeight    = currentSize.h;
      cfg.windowMaximized = window->maximized();
      mConfigManager.Save();
    });

    webview->embed(saucer::embedded::all());
    webview->serve("/main.html");

    // --- VM → GUI: translate ViewModel events into JS execute() calls ---

    mViewModel.onRoomAdded.subscribe([this](const ClientConfig::KnownRoom& room)
    {
      if (!mExecuteJs) return;
      mExecuteJs(std::format("addKnownRoom(\"{}\", {}, \"{}\")",
                             JsUtils::EscapeString(room.address),
                             room.port,
                             JsUtils::EscapeString(room.roomName)));
    });

    mViewModel.onRoomEntryResult.subscribe([this](bool success, const std::string& errorMessage)
    {
      if (!mExecuteJs) return;
      mExecuteJs(std::format("handleRoomEntryResponse({}, \"{}\")",
                             success ? "true" : "false",
                             JsUtils::EscapeString(errorMessage)));
    });

    mViewModel.onActiveRoomChanged.subscribe([this](const std::string& address, uint16_t port,
                                                    const std::string& roomName,
                                                    const std::string& userName)
    {
      if (!mExecuteJs) return;
      mExecuteJs(std::format("setActiveRoom(\"{}\", {}, \"{}\", \"{}\")",
                             JsUtils::EscapeString(address),
                             port,
                             JsUtils::EscapeString(roomName),
                             JsUtils::EscapeString(userName)));
    });

    mViewModel.onNewChatMessage.subscribe([this](const std::string& userName, const std::string& text)
    {
      if (!mExecuteJs) return;
      mExecuteJs(std::format("appendChatMessage(\"{}\", \"{}\")",
                             JsUtils::EscapeString(userName),
                             JsUtils::EscapeString(text)));
    });

    mViewModel.onNewChatImage.subscribe([this](const std::string& userName,
                                               const std::vector<std::uint8_t>& imageData)
    {
      if (!mExecuteJs) return;
      const std::string b64 = Base64::Encode(imageData);
      mExecuteJs(std::format("appendChatImage(\"{}\", \"{}\")",
                             JsUtils::EscapeString(userName),
                             b64));
    });

    mViewModel.onRoomChatHistory.subscribe([this](const std::vector<ChatMessage>& entries)
    {
      if (!mExecuteJs) return;
      std::string jsArray = "[";
      for (std::size_t i = 0; i < entries.size(); ++i)
      {
        if (i > 0) jsArray += ",";
        const auto& e = entries[i];
        if (e.kind == ChatMessage::Kind::Image)
        {
          const std::string b64 = Base64::Encode(e.imageData);
          jsArray += std::format(R"({{"userName":"{}","imageData":"{}"}})",
                                 JsUtils::EscapeString(e.userName),
                                 b64);
        }
        else
        {
          jsArray += std::format(R"({{"userName":"{}","text":"{}"}})",
                                 JsUtils::EscapeString(e.userName),
                                 JsUtils::EscapeString(e.text));
        }
      }
      jsArray += "]";
      mExecuteJs("loadChatHistory(" + jsArray + ")");
    });

    mViewModel.onRoomUsersUpdate.subscribe([this](const std::vector<std::string>& users)
    {
      if (!mExecuteJs) return;
      std::string js = "setRoomUsers([";
      for (std::size_t i = 0; i < users.size(); ++i)
      {
        if (i > 0) js += ",";
        js += "\"" + JsUtils::EscapeString(users[i]) + "\"";
      }
      js += "])";
      mExecuteJs(js);
    });

    mViewModel.onUserSpeaking.subscribe([this](const std::string& userName, bool isSpeaking)
    {
      if (!mExecuteJs) return;
      mExecuteJs(std::format("setUserSpeaking(\"{}\", {})",
                             JsUtils::EscapeString(userName),
                             isSpeaking ? "true" : "false"));
    });

    mViewModel.onServerStatusChanged.subscribe([this](const std::string& address, uint16_t port,
                                                      const ServerStatus& status)
    {
      if (!mExecuteJs) return;
      mExecuteJs("setServerStatus(" + WebViewModel::BuildServerStatusJson(address, port, status) + ")");
    });

    mViewModel.onReconnectingChanged.subscribe([this](bool reconnecting)
    {
      if (!mExecuteJs) return;
      mExecuteJs(std::format("setReconnecting({})", reconnecting ? "true" : "false"));
    });

    // The user gave up on a lost room by joining another one — reset the GUI.
    mViewModel.onReconnectCancelled.subscribe([this]()
    {
      if (!mExecuteJs) return;
      mExecuteJs("clearActiveRoom()");
    });

    // When the active room is removed, tell the GUI to reset to the idle state.
    mViewModel.onActiveRoomLeft.subscribe([this]()
    {
      if (!mExecuteJs) return;
      mExecuteJs("clearActiveRoom()");
    });

    // --- JS → VM: forward exposed JS functions into the ViewModel ---

    webview->expose("publish_chat_msg", [this](std::string msg) {
      mViewModel.HandleChatMessage(std::move(msg));
    });

    webview->expose("publish_chat_image", [this](std::string b64) {
      auto imageData = Base64::Decode(b64);
      if (!imageData.empty())
        mViewModel.HandleChatImage(std::move(imageData));
    });

    webview->expose("connect_to_server", [this](std::string server, int port, std::string room,
                                                std::string password) {
      mViewModel.HandleConnectToServer(std::move(server), static_cast<uint16_t>(port),
                                       std::move(room), std::move(password));
    });

    webview->expose("switch_to_room", [this](std::string address, int port, std::string roomName) {
      mViewModel.HandleSwitchToRoom(std::move(address), static_cast<uint16_t>(port),
                                    std::move(roomName));
    });

    webview->expose("get_known_rooms", [this]() -> std::string {
      return mViewModel.GetKnownRoomsJson();
    });

    webview->expose("get_server_statuses", [this]() -> std::string {
      return mViewModel.GetServerStatusesJson();
    });

    webview->expose("toggle_voice_mute", [this](bool muted) {
      mViewModel.HandleVoiceMuteToggle(muted);
    });

    webview->expose("get_voice_enabled", [this]() -> bool {
      return mConfigManager.Get().voiceEnabled;
    });

    webview->expose("get_voice_settings", [this]() -> std::string {
      const auto& cfg = mConfigManager.Get();
      return std::format(R"({{"vadThreshold":{},"inputGain":{}}})",
                         cfg.vadMinRmsFloor, cfg.inputGain);
    });

    webview->expose("apply_voice_settings", [this](double vad, double gain) {
      mViewModel.HandleSetVoiceSettings(static_cast<float>(vad),
                                        static_cast<float>(gain));
    });

    webview->expose("save_voice_settings", [this](double vad, double gain) {
      auto& cfg = mConfigManager.Get();
      cfg.vadMinRmsFloor = static_cast<float>(vad);
      cfg.inputGain    = static_cast<float>(gain);
      mConfigManager.Save();
      mViewModel.HandleSetVoiceSettings(static_cast<float>(vad),
                                        static_cast<float>(gain));
    });

    // {"inputs":[...],"outputs":[...],"selectedInput":"...","selectedOutput":"..."}
    // The selected names may be missing from the lists if a device is unplugged.
    webview->expose("get_audio_devices", [this]() -> std::string {
      const auto& cfg = mConfigManager.Get();
      std::string json = mViewModel.GetAudioDevicesJson();
      json.pop_back(); // strip the closing brace to append the selection
      json += std::format(R"(,"selectedInput":"{}","selectedOutput":"{}"}})",
                          JsUtils::EscapeString(cfg.inputDevice),
                          JsUtils::EscapeString(cfg.outputDevice));
      return json;
    });

    webview->expose("apply_audio_devices", [this](std::string input, std::string output) {
      mViewModel.HandleSetAudioDevices(std::move(input), std::move(output));
    });

    webview->expose("save_audio_devices", [this](std::string input, std::string output) {
      auto& cfg = mConfigManager.Get();
      cfg.inputDevice  = input;
      cfg.outputDevice = output;
      mConfigManager.Save();
      mViewModel.HandleSetAudioDevices(std::move(input), std::move(output));
    });

    webview->expose("get_app_version", []() -> std::string {
      return EINKLANG_VERSION_STRING;
    });

    // The GUI shows its welcome screen when there was no config file yet
    webview->expose("is_first_start", [this]() -> bool {
      return mConfigManager.IsFirstStart();
    });

    webview->expose("get_user_name", [this]() -> std::string {
      return mConfigManager.Get().userName;
    });

    // Takes effect on the next room entry. Returns false if the name is invalid.
    webview->expose("save_user_name", [this](std::string userName) -> bool {
      const auto first = userName.find_first_not_of(" \t");
      if (first == std::string::npos) return false;
      userName = userName.substr(first, userName.find_last_not_of(" \t") - first + 1);
      if (userName.size() > 64) return false;
      mConfigManager.Get().userName = userName;
      mConfigManager.Save();
      mViewModel.SetUserName(std::move(userName));
      return true;
    });

    webview->expose("get_theme", [this]() -> std::string {
      return mConfigManager.Get().theme;
    });

    webview->expose("save_theme", [this](std::string theme) {
      // Theme ids are short lowercase slugs — reject anything else
      const bool valid = !theme.empty() && theme.size() <= 32 &&
        std::ranges::all_of(theme, [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'; });
      if (!valid) return;
      mConfigManager.Get().theme = std::move(theme);
      mConfigManager.Save();
    });

    webview->expose("get_input_rms", [this]() -> double {
      return static_cast<double>(mViewModel.GetInputRms());
    });

    webview->expose("remove_room", [this](std::string address, int port, std::string roomName) {
      // Remove from persisted config first
      auto& cfg = mConfigManager.Get();
      std::erase_if(cfg.knownRooms, [&](const ClientConfig::KnownRoom& r)
      {
        return r.address == address &&
               r.port    == static_cast<uint16_t>(port) &&
               r.roomName == roomName;
      });
      mConfigManager.Save();

      // Update the view-model (fires onActiveRoomLeft if this was the active room)
      mViewModel.HandleRemoveRoom(std::move(address), static_cast<uint16_t>(port),
                                  std::move(roomName));
    });

    webview->expose("open_url", [](std::string url) {
      // Only allow http/https — block file://, javascript:, etc.
      const bool isHttp  = url.size() > 7  && url.substr(0, 7)  == "http://";
      const bool isHttps = url.size() > 8  && url.substr(0, 8)  == "https://";
      if (!isHttp && !isHttps) return;
#ifdef _WIN32
      ::ShellExecuteW(nullptr, L"open",
                      std::wstring(url.begin(), url.end()).c_str(),
                      nullptr, nullptr, SW_SHOWNORMAL);
#elif defined(__APPLE__)
      if (::fork() == 0) { ::execl("/usr/bin/open", "open", url.c_str(), nullptr); ::_exit(0); }
#else
      if (::fork() == 0) { ::execl("/usr/bin/xdg-open", "xdg-open", url.c_str(), nullptr); ::_exit(0); }
#endif
    });

    webview->expose("remove_server", [this](std::string address, int port) {
      // Remove all rooms for this server from persisted config
      auto& cfg = mConfigManager.Get();
      std::erase_if(cfg.knownRooms, [&](const ClientConfig::KnownRoom& r)
      {
        return r.address == address && r.port == static_cast<uint16_t>(port);
      });
      mConfigManager.Save();

      // Update the view-model (fires onActiveRoomLeft if the active room was on this server)
      mViewModel.HandleRemoveServer(std::move(address), static_cast<uint16_t>(port));
    });

    webview->expose("edit_server", [this](std::string oldAddress, int oldPort,
                                          std::string newAddress, int newPort) -> std::string {
      if (newAddress.empty() || newPort < 1 || newPort > 65535)
        return mViewModel.GetKnownRoomsJson();

      // Update persisted config first
      auto& cfg = mConfigManager.Get();
      if (WebViewModel::EditServerRooms(cfg.knownRooms, oldAddress, static_cast<uint16_t>(oldPort),
                                        newAddress, static_cast<uint16_t>(newPort)))
        mConfigManager.Save();

      // Update the view-model (fires onActiveRoomLeft if the active room was on this server)
      return mViewModel.HandleEditServer(oldAddress, static_cast<uint16_t>(oldPort),
                                         newAddress, static_cast<uint16_t>(newPort));
    });

    window->show();

    // Signal that the WebView2 STA context is now established so that
    // subscribers (e.g. VoiceConnector) can safely call into WASAPI/COM.
    mViewModel.onReady.emit();

    // Drive onTick: the helper thread only posts, so subscribers run on the
    // GUI thread.  Stopped and joined when this coroutine frame unwinds.
    std::jthread ticker([this, app](std::stop_token stop)
    {
      std::mutex mutex;
      std::condition_variable_any cv;
      std::unique_lock lock(mutex);
      while (!cv.wait_for(lock, stop, WebViewModel::kTickInterval, [] { return false; }) &&
             !stop.stop_requested())
        app->post([this] { mViewModel.onTick.emit(); });
    });

    co_await app->finish();
  };

#ifdef _WIN32
  const auto appId = "app.einklang.client" + std::to_string(GetCurrentProcessId());
  return saucer::application::create({.id = appId})->run(start);
#else
  // On Linux the ID becomes the Wayland app ID, which docks match against the
  // installed .desktop file and icon (packaging/linux), so it has to be fixed.
  // Marking the GApplication non-unique stops GTK's single-instance
  // enforcement from handing a second client over to the first.
  auto app = saucer::application::create({.id = "io.github.borisbrock.Einklang"});
  g_application_set_flags(app->native<true>().application, kGApplicationNonUnique);
  return app->run(start);
#endif
}