//  SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
//  SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>

#include <ImGuiFileDialog.h>
#include <nlohmann/json.hpp>
#include <stb_image.h>

#include "common/logging/log.h"
#include "common/path_util.h"
#include "core/devtools/layer.h"
#include "core/emulator_settings.h"
#include "core/file_format/psf.h"
#include "core/file_sys/fs.h"
#include "core/file_sys/ifile.h"
#include "core/libraries/net/net_p2p.h"
#include "core/libraries/net/net_upnp.h"
#include "core/user_settings.h"
#include "emulator.h"
#include "imgui/big_picture/big_picture.h"
#include "imgui/big_picture/imgui_impl_sdl3_big_picture.h"
#include "imgui/big_picture/imgui_impl_sdlrenderer3.h"
#include "imgui/big_picture/settings_dialog_imgui.h"
#include "imgui/imgui_std.h"
#include "imgui/renderer/font_stack.h"
#include "sdl_window.h"
#include "shadnet/client.h"
#include "shadnet/server_probe.h"

namespace BigPictureMode {

constexpr float gameImageSize = 200.f;

bool done = false;
bool showSettings = false;

std::filesystem::path runEbootPath = "";
std::vector<IconInfo> gameIcons = {};

float uiScale = 1.0f;
SDL_Renderer* renderer;

namespace {

int InputTextStringResizeCallback(ImGuiInputTextCallbackData* data) {
    if (data->EventFlag == ImGuiInputTextFlags_CallbackResize) {
        auto* value = static_cast<std::string*>(data->UserData);
        IM_ASSERT(data->Buf == value->c_str());
        value->resize(static_cast<size_t>(data->BufTextLen));
        data->Buf = value->data();
    }
    return 0;
}

bool InputTextString(const char* label, std::string* value,
                     ImGuiInputTextFlags flags = ImGuiInputTextFlags_None) {
    if (value == nullptr) {
        return false;
    }
    value->reserve(value->capacity() + 1);
    return ImGui::InputText(label, value->data(), value->capacity() + 1,
                            flags | ImGuiInputTextFlags_CallbackResize,
                            InputTextStringResizeCallback, value);
}

std::filesystem::path UpdateChecker(const std::string sceItem, std::filesystem::path game_folder) {
    std::filesystem::path updatedPath = "";
    std::filesystem::path basePath = game_folder.parent_path();
    std::string fileName;
    std::string item = "sce_sys/" + sceItem;

    if (Core::FileSys::IsZArchiveFile(game_folder)) {
        fileName = Core::FileSys::StripZArchiveExtension(game_folder).filename().string();
    } else {
        fileName = game_folder.filename().string();
    }

    if (std::filesystem::exists(basePath / (fileName + "-UPDATE") / item)) {
        updatedPath = basePath / (fileName + "-UPDATE") / item;
    } else if (Core::FileSys::ResolveGameFilePath(basePath / (fileName + "-UPDATE.zar"), item)
                   .has_value()) {
        updatedPath =
            Core::FileSys::ResolveGameFilePath(basePath / (fileName + "-UPDATE.zar"), item).value();
    } else if (std::filesystem::exists(basePath / (fileName + "-patch") / item)) {
        updatedPath = basePath / (fileName + "-patch") / item;
    } else if (Core::FileSys::ResolveGameFilePath(basePath / (fileName + "-patch.zar"), item)
                   .has_value()) {
        updatedPath =
            Core::FileSys::ResolveGameFilePath(basePath / (fileName + "-patch.zar"), item).value();
    } else if (Core::FileSys::ResolveGameFilePath(game_folder, item).has_value()) {
        updatedPath = Core::FileSys::ResolveGameFilePath(game_folder, item).value();
    }

    return updatedPath;
}

void SetGameIcons(std::vector<IconInfo>& gameIcons) {
    ImGuiStyle& style = ImGui::GetStyle();
    const float maxAvailableWidth = ImGui::GetContentRegionAvail().x;
    const float itemSpacing = style.ItemSpacing.x; // already scaled
    const float padding = 10.0f * uiScale;
    float rowContentWidth = gameImageSize * uiScale + itemSpacing;

    for (int i = 0; i < gameIcons.size(); i++) {
        ImGui::BeginGroup();
        std::string ButtonName = "Button" + std::to_string(i);
        const char* ButtonNameChar = ButtonName.c_str();

        bool buttonFocused = (ImGui::GetID(ButtonNameChar) == ImGui::GetFocusID());
        if (buttonFocused) {
            ImGui::PushStyleColor(ImGuiCol_Button,
                                  ImGui::GetStyle().Colors[ImGuiCol_ButtonHovered]);
        }

        ImTextureID id = gameIcons[i].textureId;
        if (id != nullptr) {
            if (ImGui::ImageButton(ButtonNameChar, id,
                                   ImVec2(gameImageSize * uiScale, gameImageSize * uiScale))) {
                done = true;
                Core::FileSys::MntPoints::ignore_game_patches =
                    ImGui::IsKeyDown(ImGuiKey::ImGuiKey_LeftCtrl);
                runEbootPath = gameIcons[i].ebootPath;
            }
        }

        if (buttonFocused) {
            ImGui::PopStyleColor();
        }

        // Scroll to item only when newly-focused
        if (ImGui::IsItemFocused() && !gameIcons[i].focusState) {
            ImGui::SetScrollHereY(0.5f);
        }

        if (ImGui::IsWindowFocused()) {
            gameIcons[i].focusState = ImGui::IsItemFocused();
        }

        ImGui::PushTextWrapPos(ImGui::GetCursorPos().x + gameImageSize * uiScale);
        ImGui::TextWrapped("%s", gameIcons[i].title.c_str());
        ImGui::PopTextWrapPos();
        ImGui::EndGroup();

        // Use same line if content fits horizontally, move to next line if not
        rowContentWidth += (gameImageSize * uiScale + itemSpacing * 2 + padding);
        if (rowContentWidth < maxAvailableWidth) {
            ImGui::SameLine(0.0f, padding);
        } else {
            ImGui::Dummy(ImVec2(0.0f, padding));
            rowContentWidth = gameImageSize * uiScale + itemSpacing;
        }
    }
}

struct MajkaOverrideRow {
    std::string match;
    std::string target;
    bool enabled = true;
};

enum class MajkaPage { Home, Games, Profiles, Network, Overrides, Settings };
static MajkaPage majkaPage = MajkaPage::Home;
static std::vector<MajkaOverrideRow> majkaOverrideRows;
static bool majkaOverridesLoaded = false;
static bool majkaOverridesPerGame = true;
static std::string majkaTitleId = "CUSA03173";
static int majkaSelectedOverride = -1;
static int majkaSelectedUser = 1000;
static std::string majkaNetworkMessage;
static std::atomic<int> majkaNetTestState{0}; // 0 idle, 1 running, 2 reachable, -1 failed
static std::mutex majkaNetTestMutex;
static std::string majkaNetTestResult;
static std::thread majkaNetTestThread;
static std::atomic<int> majkaThdTestState{
    0}; // 0 idle, 1 running, 2 all checks passed, -1 one or more failed
static std::mutex majkaThdTestMutex;
static std::string majkaThdTestResult;
static std::thread majkaThdTestThread;
static std::atomic<int> majkaP2PTestState{0};
static std::mutex majkaP2PTestMutex;
static std::string majkaP2PTestResult;
static std::thread majkaP2PTestThread;

static bool MajkaHasNonWhitespace(const std::string& value);

static void MajkaStartNetworkTest() {
    if (majkaNetTestState.load() == 1)
        return;
    if (majkaNetTestThread.joinable())
        majkaNetTestThread.join();
    if (majkaThdTestThread.joinable())
        majkaThdTestThread.join();
    if (majkaP2PTestThread.joinable())
        majkaP2PTestThread.join();

    std::string endpoint = EmulatorSettings.GetShadNetServer();
    const std::string webApiEndpoint = EmulatorSettings.GetShadNetWebApiServer();
    const User* selectedUser = UserManagement.GetUserByID(majkaSelectedUser);
    const std::string npid = selectedUser && MajkaHasNonWhitespace(selectedUser->shadnet_npid)
                                 ? selectedUser->shadnet_npid
                                 : std::string{};
    const std::string password =
        selectedUser && MajkaHasNonWhitespace(selectedUser->shadnet_password)
            ? selectedUser->shadnet_password
            : std::string{};
    const std::string token = selectedUser ? selectedUser->shadnet_token : std::string{};
    const u16 udpPortValue =
        static_cast<u16>(std::clamp(EmulatorSettings.GetShadNetMatchingUdpPort(), 1, 65535));
    std::string host = endpoint;
    u16 port = 31313;
    const auto colon = endpoint.rfind(':');
    if (colon != std::string::npos && endpoint.find(']') == std::string::npos) {
        host = endpoint.substr(0, colon);
        try {
            const std::string port_text = endpoint.substr(colon + 1);
            size_t parsed_chars = 0;
            const auto parsed_port = std::stoul(port_text, &parsed_chars);
            if (parsed_chars != port_text.size() || parsed_port == 0 || parsed_port > 65535) {
                std::lock_guard lock(majkaNetTestMutex);
                majkaNetTestResult = "Invalid shadNet server port. Expected 1-65535.";
                majkaNetTestState.store(-1);
                return;
            }
            port = static_cast<u16>(parsed_port);
        } catch (const std::exception&) {
            std::lock_guard lock(majkaNetTestMutex);
            majkaNetTestResult = "Invalid shadNet server port. Expected a numeric port.";
            majkaNetTestState.store(-1);
            return;
        }
    }

    if (host.empty()) {
        std::lock_guard lock(majkaNetTestMutex);
        majkaNetTestResult = "shadNet server address is empty.";
        majkaNetTestState.store(-1);
        return;
    }

    majkaNetTestState.store(1);
    {
        std::lock_guard lock(majkaNetTestMutex);
        majkaNetTestResult =
            "Testing shadNet TCP handshake, WebAPI, UDP matching/STUN and profile credentials...";
    }
    majkaNetTestThread = std::thread(
        [host = std::move(host), port, udpPortValue, webApiEndpoint, npid, password, token] {
            const ShadNet::ProbeInfo probe = ShadNet::ProbeServer(host, port);
            const ShadNet::UdpProbeInfo udp = ShadNet::ProbeShadNetUdp(host, udpPortValue);
            const ShadNet::HttpProbeInfo webApi = ShadNet::ProbeWebApi(webApiEndpoint);
            ShadNet::ShadNetLoginProbeInfo login;
            if (probe.result == ShadNet::ProbeResult::Ok)
                login = ShadNet::ProbeShadNetLogin(host, port, npid, password, token);
            else
                login.detail = "Skipped because the ServerInfo handshake failed";

            const bool handshakeOk = probe.result == ShadNet::ProbeResult::Ok;
            const bool loginOk = login.attempted && login.credentials_valid;
            const bool loginServicesOk = handshakeOk && webApi.reachable && loginOk;
            const bool ok = loginServicesOk && udp.reachable;
            std::string result =
                fmt::format("shadNet TCP ServerInfo {}:{}: {}.", host, port, probe.detail) +
                fmt::format("\nshadNet WebAPI {}: {}.", webApiEndpoint, webApi.detail) +
                fmt::format("\nshadNet Matching/STUN UDP {}: {} — {}.", udpPortValue,
                            udp.reachable ? "OK" : "FAILED", udp.detail) +
                fmt::format("\nshadNet account login: {}.", login.detail);
            if (probe.result != ShadNet::ProbeResult::Ok)
                result += "\nAccount login skipped because the TCP ServerInfo handshake failed.";
            else if (loginServicesOk && !udp.reachable)
                result += "\nshadNet login works, but Matching2/P2P is not ready: co-op and PvP "
                          "need a valid UDP response from the configured Matching2 port.";
            {
                std::lock_guard lock(majkaNetTestMutex);
                majkaNetTestResult = std::move(result);
            }
            majkaNetTestState.store(ok ? 2 : -1);
        });
}

static void MajkaStartThdTest() {
    if (majkaThdTestState.load() == 1)
        return;
    if (majkaThdTestThread.joinable())
        majkaThdTestThread.join();

    // The THD backend is configured from controller slot 1 in InitHLELibs.
    const User* user = UserManagement.GetUserByPlayerIndex(1);
    const std::string token = user ? user->thd_token : std::string{};
    const std::string onlineId = user ? user->thd_online_id : std::string{};
    majkaThdTestState.store(1);
    {
        std::lock_guard lock(majkaThdTestMutex);
        majkaThdTestResult = "Testing THD game API, session service, STUN and account token...";
    }
    majkaThdTestThread = std::thread([token, onlineId] {
        const ShadNet::ThdProbeInfo probe = ShadNet::ProbeTheHuntersDream(token, onlineId);
        const bool ok = probe.game_api.reachable && probe.session_api.reachable &&
                        probe.stun_reachable && probe.session_authentication.reachable;
        const auto line = [](const char* name, bool passed, const std::string& detail) {
            return fmt::format("{}: {} — {}", name, passed ? "OK" : "FAILED", detail);
        };
        std::string result =
            line("THD account web HTTPS 443 (reachability only)", probe.authentication.reachable,
                 probe.authentication.detail) +
            "\n" +
            line("Game API HTTPS 443 /bb-eu/ss.info", probe.game_api.reachable,
                 probe.game_api.detail) +
            "\n" +
            line("Alternate game API HTTPS 20443", probe.game_api_20443.reachable,
                 probe.game_api_20443.detail) +
            "\n" +
            line("Session API HTTPS 18671", probe.session_api.reachable, probe.session_api.detail) +
            "\n" + line("STUN UDP 3478", probe.stun_reachable, probe.stun_detail) + "\n" +
            line("THD session token HTTPS 18671 /np/events/poll",
                 probe.session_authentication.reachable, probe.session_authentication.detail);
        {
            std::lock_guard lock(majkaThdTestMutex);
            majkaThdTestResult = std::move(result);
        }
        majkaThdTestState.store(ok ? 2 : -1);
    });
}

static void MajkaStartP2PTest() {
    if (majkaP2PTestState.load() == 1)
        return;
    if (majkaP2PTestThread.joinable())
        majkaP2PTestThread.join();

    const int port = EmulatorSettings.GetP2PPort();
    const bool upnpEnabled = EmulatorSettings.IsUPnPEnabled();
    majkaP2PTestState.store(1);
    {
        std::lock_guard lock(majkaP2PTestMutex);
        majkaP2PTestResult = "Checking local UDP port and UPnP router discovery...";
    }
    majkaP2PTestThread = std::thread([port, upnpEnabled] {
        const u16 boundPort = Libraries::Net::GetP2PBoundPort();
        ShadNet::HttpProbeInfo local;
        if (boundPort != 0) {
            local.reachable = true;
            local.status = boundPort;
            local.detail = fmt::format("UDP {} is already bound by the emulator", boundPort);
        } else {
            local = ShadNet::ProbeLocalUdpPort(static_cast<u16>(std::max(port, 0)));
        }
        const int mapPort = boundPort != 0 ? boundPort : port;
        std::string result =
            fmt::format("Local P2P UDP port {}: {}.",
                        port == 0 ? "automatic" : std::to_string(port), local.detail);
        bool ok = local.reachable;
        if (upnpEnabled && mapPort > 0 && local.reachable) {
            auto& upnp = Libraries::Net::UPnPClient::Instance();
            upnp.SetP2PFeaturesEnabled(true);
            upnp.Start();
            upnp.MapPortAsync(static_cast<u16>(mapPort));
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
            while (!upnp.IsPortMappingComplete() && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            if (upnp.IsPortMappingComplete() && upnp.IsPortMappingSuccessful()) {
                result += fmt::format("\nUPnP: UDP {} successfully mapped; external IP {}.",
                                      mapPort, upnp.GetExternalIpString());
            } else if (upnp.IsPortMappingComplete()) {
                result += fmt::format("\nUPnP: router did not create UDP {} mapping. Check the "
                                      "emulator log for the router's error.",
                                      mapPort);
                ok = false;
            } else {
                result += "\nUPnP: mapping request timed out; no confirmed router mapping.";
                ok = false;
            }
        } else if (!upnpEnabled) {
            result += "\nUPnP: disabled in Majka network settings.";
        } else if (mapPort == 0) {
            result += "\nUPnP: no fixed P2P port is bound yet; start the game before mapping "
                      "an automatically selected port.";
        }
        {
            std::lock_guard lock(majkaP2PTestMutex);
            majkaP2PTestResult = std::move(result);
        }
        majkaP2PTestState.store(ok ? 2 : -1);
    });
}

static bool MajkaValidTitleId(const std::string& titleId) {
    if (titleId.size() != 9)
        return false;
    for (size_t i = 0; i < 4; ++i) {
        if (titleId[i] < 'A' || titleId[i] > 'Z')
            return false;
    }
    for (size_t i = 4; i < 9; ++i) {
        if (titleId[i] < '0' || titleId[i] > '9')
            return false;
    }
    return true;
}

static std::filesystem::path MajkaOverridesPath() {
    const auto userDir = Common::FS::GetUserPath(Common::FS::PathType::UserDir);
    if (majkaOverridesPerGame) {
        return userDir / "host_overrides" / (majkaTitleId + ".json");
    }
    return userDir / "host_overrides.json";
}

static bool MajkaSaveOverrides();

static void MajkaLoadOverrides() {
    majkaOverrideRows.clear();
    if (majkaOverridesPerGame && !MajkaValidTitleId(majkaTitleId)) {
        majkaNetworkMessage =
            "Invalid title ID. Expected four capital letters followed by five digits.";
        majkaOverridesLoaded = true;
        return;
    }
    const auto path = MajkaOverridesPath();
    std::ifstream in(path);
    auto loadedPath = path;
    if (!in.good() && majkaOverridesPerGame) {
        in.clear();
        const auto globalPath =
            Common::FS::GetUserPath(Common::FS::PathType::UserDir) / "host_overrides.json";
        in.open(globalPath);
        if (in.good())
            loadedPath = globalPath;
    }
    if (in.good()) {
        LOG_INFO(ImGui, "Majka: loading host overrides from {}", loadedPath.string());
        try {
            nlohmann::json root;
            in >> root;
            if (root.is_object()) {
                for (auto it = root.begin(); it != root.end(); ++it) {
                    if (!it.value().is_string())
                        continue;
                    std::string match = it.key();
                    bool enabled = true;
                    if (!match.empty() && match.front() == '_') {
                        enabled = false;
                        match.erase(match.begin());
                    }
                    majkaOverrideRows.push_back({match, it.value().get<std::string>(), enabled});
                }
            }
        } catch (const std::exception& e) {
            LOG_ERROR(ImGui, "Majka: failed to read host overrides {}: {}", loadedPath.string(),
                      e.what());
        }
    } else if (majkaOverridesPerGame && majkaTitleId == "CUSA03173") {
        // The four-rule mapping verified with vanilla shadPS4 and The Hunter's Dream.
        majkaOverrideRows = {
            {"https://ss4.scej-network.jp:20443", "https://thehuntersdream.com:20443", true},
            {"ss4.scej-network.jp", "https://thehuntersdream.com:20443", true},
            {"bb-playlog-test.s3.amazonaws.com", "https://thehuntersdream.com:20443", true},
            {"bb-playlog-prod.s3.amazonaws.com", "https://thehuntersdream.com:20443", true},
        };
    }
    majkaOverridesLoaded = true;
}

static bool MajkaValidEndpoint(const std::string& value, bool target) {
    if (value.empty())
        return false;
    if (value == "*" && !target)
        return true;
    std::string rest = value;
    const auto sep = rest.find("://");
    if (sep != std::string::npos) {
        const auto scheme = rest.substr(0, sep);
        if (scheme != "http" && scheme != "https")
            return false;
        rest.erase(0, sep + 3);
    }
    if (rest.empty())
        return false;
    const auto colon = rest.rfind(':');
    if (colon != std::string::npos) {
        if (colon == 0)
            return false;
        const auto portText = rest.substr(colon + 1);
        if (portText.empty() || !std::all_of(portText.begin(), portText.end(),
                                             [](unsigned char c) { return std::isdigit(c); }))
            return false;
        try {
            const auto port = std::stoul(portText);
            if (port == 0 || port > 65535)
                return false;
        } catch (...) {
            return false;
        }
    }
    return true;
}

static bool MajkaSaveOverrides() {
    if (majkaOverridesPerGame && !MajkaValidTitleId(majkaTitleId)) {
        majkaNetworkMessage = "Invalid title ID. Overrides were not saved.";
        return false;
    }
    nlohmann::json root = nlohmann::json::object();
    for (const auto& row : majkaOverrideRows) {
        if (row.match.empty() && row.target.empty())
            continue;
        if (!MajkaValidEndpoint(row.match, false) || !MajkaValidEndpoint(row.target, true)) {
            majkaNetworkMessage = "Invalid host rule. Check match and redirect target.";
            return false;
        }
        const std::string key = row.enabled ? row.match : "_" + row.match;
        if (root.contains(key)) {
            majkaNetworkMessage = "Duplicate host rule: " + row.match;
            return false;
        }
        root[key] = row.target;
    }

    const auto path = MajkaOverridesPath();
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (majkaOverridesPerGame && root.empty()) {
        std::filesystem::remove(path, ec);
        majkaNetworkMessage = "Per-game list cleared. Global overrides will be used.";
        return true;
    }
    const auto tempPath = path.string() + ".tmp";
    {
        std::ofstream out(tempPath, std::ios::binary | std::ios::trunc);
        if (!out) {
            majkaNetworkMessage = "Cannot write override file: " + path.string();
            return false;
        }
        out << root.dump(4) << '\n';
        if (!out.good()) {
            majkaNetworkMessage = "Failed while writing override file.";
            return false;
        }
    }
    std::filesystem::rename(tempPath, path, ec);
    if (ec) {
        std::filesystem::remove(path, ec);
        ec.clear();
        std::filesystem::rename(tempPath, path, ec);
    }
    if (ec) {
        majkaNetworkMessage = "Cannot replace override file: " + ec.message();
        return false;
    }
    majkaNetworkMessage = "Host Override saved. Restart the emulator to reload rules.";
    return true;
}

static void DrawMajkaNetworkPage() {
    ImGui::Text("NETWORK / SHADNET");
    ImGui::Separator();
    bool connected = EmulatorSettings.IsConnectedToNetwork();
    if (ImGui::Checkbox("Network Connected", &connected)) {
        EmulatorSettings.SetConnectedToNetwork(connected);
        EmulatorSettings.Save();
    }
    bool shadnet = EmulatorSettings.IsShadNetEnabledSetting();
    if (ImGui::Checkbox("Enable shadNet", &shadnet)) {
        EmulatorSettings.SetShadNetEnabled(shadnet);
        EmulatorSettings.Save();
    }
    bool upnp = EmulatorSettings.IsUPnPEnabled();
    if (ImGui::Checkbox("Enable UPnP", &upnp)) {
        EmulatorSettings.SetUPnPEnabled(upnp);
        EmulatorSettings.Save();
    }
    bool disableHttps = EmulatorSettings.IsForcedHttpsDisabled();
    if (ImGui::Checkbox("Disable HTTPS (not recommended)", &disableHttps)) {
        EmulatorSettings.SetForcedHttpsDisabled(disableHttps);
        EmulatorSettings.Save();
    }
    ImGui::SameLine();
    ImGui::TextDisabled("Keep OFF for THD / secure server connections.");

    static std::array<char, 256> server{};
    static std::array<char, 256> webApi{};
    static int p2pPort = 3658;
    static int matchingUdpPort = 31314;
    static bool fieldsLoaded = false;
    if (!fieldsLoaded) {
        const auto a = EmulatorSettings.GetShadNetServer();
        const auto b = EmulatorSettings.GetShadNetWebApiServer();
        std::snprintf(server.data(), server.size(), "%s", a.c_str());
        std::snprintf(webApi.data(), webApi.size(), "%s", b.c_str());
        p2pPort = EmulatorSettings.GetP2PPort();
        matchingUdpPort = EmulatorSettings.GetShadNetMatchingUdpPort();
        fieldsLoaded = true;
    }
    ImGui::Separator();
    ImGui::Text("shadNet Server");
    ImGui::SetNextItemWidth(-1);
    ImGui::InputText("##majka_shadnet_server", server.data(), server.size());
    ImGui::Text("Web API Server");
    ImGui::SetNextItemWidth(-1);
    ImGui::InputText("##majka_webapi_server", webApi.data(), webApi.size());
    ImGui::Text("shadNet Matching2 UDP Port");
    ImGui::SetNextItemWidth(180.0f * uiScale);
    ImGui::InputInt("##majka_matching_udp_port", &matchingUdpPort);
    matchingUdpPort = std::clamp(matchingUdpPort, 1, 65535);
    ImGui::Text("Local P2P Port");
    ImGui::SetNextItemWidth(180.0f * uiScale);
    ImGui::InputInt("##majka_p2p_port", &p2pPort);
    p2pPort = std::clamp(p2pPort, 0, 65535);
    if (ImGui::Button("Save Network Settings")) {
        EmulatorSettings.SetShadNetServer(server.data());
        EmulatorSettings.SetShadNetWebApiServer(webApi.data());
        EmulatorSettings.SetShadNetMatchingUdpPort(matchingUdpPort);
        EmulatorSettings.SetP2PPort(p2pPort);
        EmulatorSettings.Save();
        majkaNetworkMessage = "Network settings saved.";
    }
    ImGui::SameLine();
    if (ImGui::Button("Test shadNet Login + P2P"))
        MajkaStartNetworkTest();
    ImGui::SameLine();
    if (ImGui::Button("Test THD Connection"))
        MajkaStartThdTest();
    ImGui::SameLine();
    if (ImGui::Button("Test P2P / UPnP"))
        MajkaStartP2PTest();
    const int testState = majkaNetTestState.load();
    if (testState == 1)
        ImGui::TextDisabled("Network test running...");
    {
        std::lock_guard lock(majkaNetTestMutex);
        if (!majkaNetTestResult.empty())
            ImGui::TextWrapped("%s", majkaNetTestResult.c_str());
    }
    if (!majkaNetworkMessage.empty()) {
        ImGui::TextWrapped("%s", majkaNetworkMessage.c_str());
    }
    const int thdTestState = majkaThdTestState.load();
    if (thdTestState == 1)
        ImGui::TextDisabled("THD diagnostics running...");
    {
        std::lock_guard lock(majkaThdTestMutex);
        if (!majkaThdTestResult.empty())
            ImGui::TextWrapped("%s", majkaThdTestResult.c_str());
    }
    if (majkaP2PTestState.load() == 1)
        ImGui::TextDisabled("P2P / UPnP diagnostics running...");
    {
        std::lock_guard lock(majkaP2PTestMutex);
        if (!majkaP2PTestResult.empty())
            ImGui::TextWrapped("%s", majkaP2PTestResult.c_str());
    }
    ImGui::Separator();
    ImGui::TextWrapped(
        "shadNet checks TCP ServerInfo, WebAPI HTTP, a real profile login and the Matching2 UDP "
        "response. Login and asynchronous online data can work without UDP, but co-op/PvP requires "
        "the configured Matching2 port to answer. THD checks account web reachability on HTTPS "
        "443, "
        "Bloodborne ss.info on HTTPS 20443, session HTTPS 18671, STUN UDP 3478 (including its "
        "BBHOST relay offer), and the profile token through /np/events/poll on HTTPS 18671.");
}

static bool MajkaHasNonWhitespace(const std::string& value) {
    return std::any_of(value.begin(), value.end(),
                       [](unsigned char c) { return !std::isspace(c); });
}

static void DrawMajkaProfilesPage() {
    ImGui::Text("PROFILES / SHADNET ACCOUNT");
    ImGui::Separator();
    auto& manager = UserManagement;
    const auto& users = manager.GetAllUsers();
    if (auto* primary = manager.GetUserByPlayerIndex(1); primary && majkaSelectedUser == 1000) {
        majkaSelectedUser = primary->user_id;
    }
    if (users.empty()) {
        ImGui::TextDisabled("No local user profiles are available.");
        return;
    }
    if (!manager.GetUserByID(majkaSelectedUser)) {
        majkaSelectedUser = users.front().user_id;
    }
    ImGui::BeginChild("##majka_profile_list", ImVec2(260.0f * uiScale, 0), true);
    for (const auto& user : users) {
        const std::string label = user.user_name + "  [" + std::to_string(user.user_id) + "]";
        if (ImGui::Selectable(label.c_str(), majkaSelectedUser == user.user_id)) {
            majkaSelectedUser = user.user_id;
        }
    }
    ImGui::EndChild();
    ImGui::SameLine();
    ImGui::BeginGroup();
    User* user = manager.GetUserByID(majkaSelectedUser);
    if (user) {
        ImGui::Text("%s", user->user_name.c_str());
        ImGui::TextDisabled("Local ID: %d | Player slot: %d", user->user_id, user->player_index);
        ImGui::Text("shadNet Login (NPID)");
        ImGui::SetNextItemWidth(-1);
        InputTextString("##majka_npid", &user->shadnet_npid);
        ImGui::Text("shadNet Password");
        ImGui::SetNextItemWidth(-1);
        InputTextString("##majka_password", &user->shadnet_password, ImGuiInputTextFlags_Password);
        if (ImGui::Checkbox("Enable shadNet for this profile", &user->shadnet_enabled) &&
            user->shadnet_enabled) {
            user->thd_enabled = false;
        }
        ImGui::Separator();
        ImGui::Text("The Hunter's Dream Account");
        if (ImGui::Checkbox("Enable THD backend instead of shadNet", &user->thd_enabled) &&
            user->thd_enabled) {
            user->shadnet_enabled = false;
        }
        ImGui::Text("THD Online ID");
        ImGui::SetNextItemWidth(-1);
        InputTextString("##majka_thd_online_id", &user->thd_online_id);
        ImGui::Text("THD Token");
        ImGui::SetNextItemWidth(-1);
        InputTextString("##majka_thd_token", &user->thd_token, ImGuiInputTextFlags_Password);
        ImGui::TextDisabled("THD credentials are separate from the shadNet NPID and password.");
        ImGui::TextDisabled(
            "THD replaces the game's NP/sceNet backend; it is not an extra shadNet login.");
        ImGui::TextDisabled("For classic shadNet + Host Override, leave THD disabled.");
        ImGui::TextDisabled("THD reads controller slot 1. Set this profile as Primary before "
                            "testing or launching.");
        ImGui::TextDisabled("The THD token is stored in this local user profile.");
        ImGui::TextDisabled("Authentication server: %s",
                            EmulatorSettings.GetShadNetServer().c_str());
        ImGui::TextDisabled("Web API server: %s",
                            EmulatorSettings.GetShadNetWebApiServer().c_str());
        if (ImGui::Button("Save Profile")) {
            if (user->shadnet_enabled && (!MajkaHasNonWhitespace(user->shadnet_npid) ||
                                          !MajkaHasNonWhitespace(user->shadnet_password))) {
                majkaNetworkMessage =
                    "Cannot enable shadNet for this profile: enter both NPID and password.";
            } else if (user->thd_enabled && (!MajkaHasNonWhitespace(user->thd_online_id) ||
                                             !MajkaHasNonWhitespace(user->thd_token))) {
                majkaNetworkMessage =
                    "Cannot enable THD for this profile: enter both Online ID and token.";
            } else {
                const auto first =
                    std::find_if_not(user->shadnet_npid.begin(), user->shadnet_npid.end(),
                                     [](unsigned char c) { return std::isspace(c); });
                const auto last =
                    std::find_if_not(user->shadnet_npid.rbegin(), user->shadnet_npid.rend(),
                                     [](unsigned char c) { return std::isspace(c); })
                        .base();
                user->shadnet_npid = first < last ? std::string(first, last) : std::string{};
                const auto thdFirst =
                    std::find_if_not(user->thd_online_id.begin(), user->thd_online_id.end(),
                                     [](unsigned char c) { return std::isspace(c); });
                const auto thdLast =
                    std::find_if_not(user->thd_online_id.rbegin(), user->thd_online_id.rend(),
                                     [](unsigned char c) { return std::isspace(c); })
                        .base();
                user->thd_online_id =
                    thdFirst < thdLast ? std::string(thdFirst, thdLast) : std::string{};
                if (user->thd_online_id.size() > 16)
                    user->thd_online_id.resize(16);
                manager.Save();
                majkaNetworkMessage =
                    user->thd_enabled
                        ? "THD credentials saved. Set this profile as Primary User (slot 1) before "
                          "launching the THD backend."
                        : (user->shadnet_enabled
                               ? "shadNet credentials saved for this profile. Account login occurs "
                                 "when the emulator starts shadNet."
                               : "Profile saved locally.");
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("Set as Primary User")) {
            manager.SetDefaultUser(static_cast<u32>(user->user_id));
            majkaNetworkMessage = "Primary profile selected for controller slot 1.";
        }
        ImGui::TextDisabled("%s", user->logged_in ? "Local user service: logged in"
                                                  : "Local user service: not logged in");
    }
    ImGui::EndGroup();
}

static bool MajkaImportOverrides(const std::filesystem::path& path) {
    std::ifstream in(path);
    if (!in) {
        majkaNetworkMessage = "Cannot open import file: " + path.string();
        return false;
    }
    try {
        nlohmann::json root;
        in >> root;
        if (!root.is_object()) {
            majkaNetworkMessage = "Import file must contain a JSON object.";
            return false;
        }
        std::vector<MajkaOverrideRow> imported;
        for (auto it = root.begin(); it != root.end(); ++it) {
            if (!it.value().is_string())
                continue;
            std::string match = it.key();
            bool enabled = true;
            if (!match.empty() && match.front() == '_') {
                enabled = false;
                match.erase(match.begin());
            }
            imported.push_back({match, it.value().get<std::string>(), enabled});
        }
        majkaOverrideRows = std::move(imported);
        majkaSelectedOverride = -1;
        majkaNetworkMessage =
            "Imported " + std::to_string(majkaOverrideRows.size()) + " rules. Save to apply.";
        return true;
    } catch (const std::exception& e) {
        majkaNetworkMessage = std::string("Invalid JSON: ") + e.what();
        return false;
    }
}

static bool MajkaExportOverrides(const std::filesystem::path& path) {
    nlohmann::json root = nlohmann::json::object();
    for (const auto& row : majkaOverrideRows) {
        if (row.match.empty() && row.target.empty())
            continue;
        if (!MajkaValidEndpoint(row.match, false) || !MajkaValidEndpoint(row.target, true)) {
            majkaNetworkMessage = "Cannot export: invalid host rule.";
            return false;
        }
        const std::string key = row.enabled ? row.match : "_" + row.match;
        if (root.contains(key)) {
            majkaNetworkMessage = "Cannot export duplicate host rule: " + row.match;
            return false;
        }
        root[key] = row.target;
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        majkaNetworkMessage = "Cannot create export file: " + path.string();
        return false;
    }
    out << root.dump(4) << '\n';
    majkaNetworkMessage =
        out.good() ? "Host Override list exported." : "Export failed while writing.";
    return out.good();
}

static void DrawMajkaOverridesPage() {
    ImGui::Text("HOST OVERRIDE");
    ImGui::Separator();
    if (ImGui::RadioButton("Global", !majkaOverridesPerGame)) {
        majkaOverridesPerGame = false;
        MajkaLoadOverrides();
    }
    ImGui::SameLine();
    if (ImGui::RadioButton("Per-game", majkaOverridesPerGame)) {
        majkaOverridesPerGame = true;
        MajkaLoadOverrides();
    }
    if (majkaOverridesPerGame) {
        ImGui::SameLine();
        ImGui::SetNextItemWidth(150.0f * uiScale);
        static std::array<char, 16> titleId{"CUSA03173"};
        if (ImGui::InputText("Title ID", titleId.data(), titleId.size())) {
            majkaTitleId = titleId.data();
        }
        if (ImGui::Button("Load")) {
            MajkaLoadOverrides();
        }
    }
    if (!majkaOverridesLoaded)
        MajkaLoadOverrides();

    ImGui::TextDisabled("%s", MajkaOverridesPath().string().c_str());
    if (ImGui::BeginTable("##majka_override_table", 3,
                          ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                              ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY,
                          ImVec2(0, ImGui::GetContentRegionAvail().y - 105.0f * uiScale))) {
        ImGui::TableSetupColumn("Enabled", ImGuiTableColumnFlags_WidthFixed, 75.0f * uiScale);
        ImGui::TableSetupColumn("Match / Source Host", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableSetupColumn("Redirect To", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableHeadersRow();
        for (int i = 0; i < static_cast<int>(majkaOverrideRows.size()); ++i) {
            auto& row = majkaOverrideRows[i];
            ImGui::PushID(i);
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::Checkbox("##enabled", &row.enabled);
            if (ImGui::IsItemActivated())
                majkaSelectedOverride = i;
            ImGui::TableSetColumnIndex(1);
            ImGui::SetNextItemWidth(-1);
            InputTextString("##match", &row.match);
            if (ImGui::IsItemActivated())
                majkaSelectedOverride = i;
            ImGui::TableSetColumnIndex(2);
            ImGui::SetNextItemWidth(-1);
            InputTextString("##target", &row.target);
            if (ImGui::IsItemActivated())
                majkaSelectedOverride = i;
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (ImGui::Button("Add Rule")) {
        majkaOverrideRows.push_back({"", "https://thehuntersdream.com:20443", true});
        majkaSelectedOverride = static_cast<int>(majkaOverrideRows.size()) - 1;
    }
    ImGui::SameLine();
    if (ImGui::Button("Import JSON")) {
        ImGuiFileDialog::Instance()->OpenDialog(
            "MajkaImportOverrides", "Import Host Overrides", "JSON files (*.json){.json}",
            Common::FS::GetUserPath(Common::FS::PathType::UserDir).string());
    }
    ImGui::SameLine();
    if (ImGui::Button("Export JSON")) {
        ImGuiFileDialog::Instance()->OpenDialog(
            "MajkaExportOverrides", "Export Host Overrides", "JSON files (*.json){.json}",
            Common::FS::GetUserPath(Common::FS::PathType::UserDir).string(),
            MajkaOverridesPath().filename().string(), 1, nullptr,
            ImGuiFileDialogFlags_ConfirmOverwrite);
    }
    if (ImGuiFileDialog::Instance()->Display("MajkaImportOverrides")) {
        if (ImGuiFileDialog::Instance()->IsOk()) {
            MajkaImportOverrides(ImGuiFileDialog::Instance()->GetFilePathName());
        }
        ImGuiFileDialog::Instance()->Close();
    }
    if (ImGuiFileDialog::Instance()->Display("MajkaExportOverrides")) {
        if (ImGuiFileDialog::Instance()->IsOk()) {
            MajkaExportOverrides(ImGuiFileDialog::Instance()->GetFilePathName());
        }
        ImGuiFileDialog::Instance()->Close();
    }
    ImGui::SameLine();
    if (ImGui::Button("Remove Selected") && majkaSelectedOverride >= 0 &&
        majkaSelectedOverride < static_cast<int>(majkaOverrideRows.size())) {
        majkaOverrideRows.erase(majkaOverrideRows.begin() + majkaSelectedOverride);
        majkaSelectedOverride = -1;
    }
    ImGui::SameLine();
    if (ImGui::Button("Restore Classic shadPS4 Rules")) {
        majkaTitleId = "CUSA03173";
        majkaOverridesPerGame = true;
        majkaOverrideRows = {
            {"https://ss4.scej-network.jp:20443", "https://thehuntersdream.com:20443", true},
            {"ss4.scej-network.jp", "https://thehuntersdream.com:20443", true},
            {"bb-playlog-test.s3.amazonaws.com", "https://thehuntersdream.com:20443", true},
            {"bb-playlog-prod.s3.amazonaws.com", "https://thehuntersdream.com:20443", true},
        };
    }
    ImGui::SameLine();
    if (ImGui::Button("Use THD Backend Ports")) {
        majkaTitleId = "CUSA03173";
        majkaOverridesPerGame = true;
        majkaOverrideRows = {
            {"*.scej-network.jp", "https://thehuntersdream.com", true},
            {"bb-playlog-test.s3.amazonaws.com", "https://thehuntersdream.com:18671", true},
            {"bb-playlog-prod.s3.amazonaws.com", "https://thehuntersdream.com:18671", true},
        };
    }
    if (ImGui::Button("Save Host Overrides"))
        MajkaSaveOverrides();
    ImGui::SameLine();
    if (ImGui::Button("Reload"))
        MajkaLoadOverrides();
    if (!majkaNetworkMessage.empty())
        ImGui::TextWrapped("%s", majkaNetworkMessage.c_str());
    ImGui::TextDisabled("Classic shadPS4 uses four explicit redirects to HTTPS 20443. The THD "
                        "backend uses *.scej-network.jp -> HTTPS 443 and play-log hosts -> HTTPS "
                        "18671, with X-BB-Token and ruleset headers. Per-game rules replace global "
                        "rules; restart after saving.");
}

static void DrawMajkaHomePage() {
    Overlay::TextCentered("MAJKA");
    Overlay::TextCentered("Bloodborne • shadPS4");
    ImGui::Separator();
    ImGui::TextWrapped("A focused, lightweight launcher for Bloodborne.");
    const bool networkReady =
        EmulatorSettings.IsConnectedToNetwork() && EmulatorSettings.IsShadNetEnabledSetting();
    ImGui::Text("Network: %s", networkReady ? "Enabled" : "Disabled");
    ImGui::Text("Primary profile: %d", majkaSelectedUser);
    ImGui::Separator();
    ImGui::Text("Installed Games");
    SetGameIcons(gameIcons);
}

} // namespace

SDL_Texture* LoadSdlTextureData(std::vector<u8> data) {
    int image_width = 0;
    int image_height = 0;
    int channels = 4;
    unsigned char* image_data = stbi_load_from_memory(
        (const unsigned char*)data.data(), (int)data.size(), &image_width, &image_height, NULL, 4);
    if (image_data == nullptr) {
        LOG_ERROR(ImGui, "Failed to load image: {}", stbi_failure_reason());
    }

    SDL_Surface* surface = SDL_CreateSurfaceFrom(image_width, image_height, SDL_PIXELFORMAT_RGBA32,
                                                 (void*)image_data, channels * image_width);
    if (surface == nullptr) {
        LOG_ERROR(ImGui, "Unable to create SDL surface: {}", SDL_GetError());
    }

    SDL_Texture* texture = SDL_CreateTextureFromSurface(renderer, surface);
    if (texture == nullptr) {
        LOG_ERROR(ImGui, "Unable to create SDL texture: {}", SDL_GetError());
    }

    SDL_DestroySurface(surface);
    stbi_image_free(image_data);

    return texture;
}

SDL_Texture* LoadSdlTextureDataFromFile(std::filesystem::path filePath) {
    std::ifstream file(filePath, std::ios::binary);
    std::vector<u8> data =
        std::vector<u8>(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    return LoadSdlTextureData(data);
}

void scanFolder(std::vector<IconInfo>& icons, std::filesystem::path folderPath, int depth) {
    if (depth > EmulatorSettings.GetBigPictureFolderDepth()) {
        return;
    }

    std::error_code ec;
    std::filesystem::directory_iterator it(folderPath, std::filesystem::directory_options::none,
                                           ec);
    std::filesystem::directory_iterator end;

    if (ec) {
        LOG_ERROR(ImGui, "Cannot open folder: {} due to filesystem error: {}", folderPath.string(),
                  ec.message());
        return;
    }

    while (it != end) {
        // For access errors getting it.path may not be safe, so log parent folder
        if (ec) {
            LOG_ERROR(ImGui, "Cannot access item inside folder {} due to error: {}",
                      folderPath.string(), ec.message());
            ec.clear();
            it.increment(ec);
            continue;
        }

        const auto& entry = *it;
        bool isEntryDir = std::filesystem::is_directory(entry, ec);

        if (ec) {
            LOG_ERROR(ImGui, "Skipping file/subfolder {} due to filesystem error: {}",
                      entry.path().string(), ec.message());
            ec.clear();
            it.increment(ec);
            continue;
        }

        if (isEntryDir && !std::filesystem::exists(entry.path() / "eboot.bin", ec)) {
            scanFolder(icons, entry.path(), depth + 1);
        }

        std::string pathstring = entry.path().filename().string();
        if (pathstring.ends_with("-UPDATE") || pathstring.ends_with("-patch") ||
            (!isEntryDir && !Core::FileSys::IsZArchiveFile(entry))) {
            it.increment(ec);
            continue;
        }

        if (Core::FileSys::IsZArchiveFile(entry)) {
            size_t start = pathstring.length() - 3;
            for (size_t i = start; i < pathstring.length(); ++i) {
                pathstring[i] =
                    static_cast<char>(std::tolower(static_cast<unsigned char>(pathstring[i])));
            }

            if (pathstring.ends_with("-UPDATE.zar") || pathstring.ends_with("-patch.zar")) {
                it.increment(ec);
                continue;
            }
        }

        IconInfo icon;
        PSF psf;
        const std::string sfoFileName = "param.sfo";
        std::filesystem::path sfoPath = UpdateChecker(sfoFileName, entry.path());

        if (std::filesystem::exists(sfoPath, ec) && psf.Open(sfoPath)) {
            if (const auto title = psf.GetString("TITLE"); title.has_value()) {
                icon.title = *title;
            }

            if (const auto title_id = psf.GetString("TITLE_ID"); title_id.has_value()) {
                icon.serial = *title_id;
            }
        } else {
            it.increment(ec);
            continue;
        }

        const std::string iconFileName = "icon0.png";
        std::filesystem::path iconPath = UpdateChecker(iconFileName, entry.path());

        SDL_Texture* texture = LoadSdlTextureDataFromFile(iconPath);
        icon.textureId = ImTextureID(texture);

        icon.ebootPath = entry.path() / "eboot.bin";
        if (Core::FileSys::IsZArchiveFile(entry.path())) {
            icon.ebootPath = entry.path();
        }

        icon.focusState = false;
        icons.push_back(icon);
        it.increment(ec);
    }
}

void GetGameIconInfo(std::vector<IconInfo>& icons) {
    icons.clear();

    for (const auto& installLoc : EmulatorSettings.GetAllGameInstallDirs()) {
        if (installLoc.enabled && std::filesystem::exists(installLoc.path)) {
            scanFolder(icons, installLoc.path, 0);
        }
    }

    std::sort(icons.begin(), icons.end(), [](const IconInfo& a, const IconInfo& b) {
        return a.title < b.title; // Alphabetical order
    });
}

void Launch(char* executableName, bool sameProcess) {
    const bool hadPerGameOverrides = std::filesystem::exists(MajkaOverridesPath());
    MajkaLoadOverrides();
    if (!hadPerGameOverrides && !majkaOverrideRows.empty())
        MajkaSaveOverrides();

    if (!SDL_Init(SDL_INIT_VIDEO)) {
        LOG_ERROR(ImGui, "SDL_INIT_VIDEO Error: {}", SDL_GetError());
        SDL_Quit();
        return;
    }

    if (!SDL_Init(SDL_INIT_GAMEPAD)) {
        LOG_ERROR(ImGui, "SDL_INIT_GAMEPAD Error: {}", SDL_GetError());
    }

    SDL_Window* window =
        SDL_CreateWindow("MAJKA | Bloodborne Launcher", 1280, 720,
                         EmulatorSettings.IsFullScreen() ? SDL_WINDOW_FULLSCREEN : 0);
    if (window == nullptr) {
        LOG_ERROR(ImGui, "SDL Window Creation Error: {}", SDL_GetError());
        SDL_Quit();
        return;
    }

    Frontend::SetDefaultWindowIcon(window);
    renderer = SDL_CreateRenderer(window, nullptr);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::StyleColorsDark();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.ConfigNavCursorVisibleAlways = true;

    ImFontConfig cfgBase;
    cfgBase.OversampleH = 2;
    cfgBase.OversampleV = 1;

    io.FontDefault = ImGui::FontStack::AddPrimaryUiFont(io.Fonts, 64.0f, 1, cfgBase, true);
    io.FontGlobalScale = 0.5f;
    // size the big picture font atlas cap from the renderer limit
    const auto max_dim = SDL_GetNumberProperty(SDL_GetRendererProperties(renderer),
                                               SDL_PROP_RENDERER_MAX_TEXTURE_SIZE_NUMBER, 8192);
    const int atlas_max = static_cast<int>(std::bit_floor(std::max<u64>(max_dim, 512)));
    io.Fonts->TexMaxWidth = atlas_max;
    io.Fonts->TexMaxHeight = atlas_max;

    ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDLRenderer3_Init(renderer);

    ImGuiEmuSettings::SettingsWindow settingsWindow(false);

    float sliderScale = 1.0f;
    auto applySettings = [&] {
        uiScale = EmulatorSettings.GetBigPictureScale() / 1000.f;
        sliderScale = uiScale;
        GetGameIconInfo(gameIcons);
        SDL_SetWindowFullscreen(window,
                                EmulatorSettings.IsFullScreen() ? SDL_WINDOW_FULLSCREEN : 0);
    };
    applySettings();

    while (!done) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            ImGui_ImplSDL3_ProcessEvent(&event);
            if (event.type == SDL_EVENT_QUIT) {
                done = true;
            }
        }

        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();

        ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.035f, 0.035f, 0.04f, 1.00f));
        ImGui::PushStyleColor(ImGuiCol_Header, ImVec4(0.34f, 0.07f, 0.10f, 1.00f));
        ImGui::PushStyleColor(ImGuiCol_HeaderHovered, ImVec4(0.48f, 0.10f, 0.14f, 1.00f));
        ImGui::PushStyleColor(ImGuiCol_SliderGrabActive, ImVec4(0.62f, 0.13f, 0.18f, 0.90f));
        ImGui::PushStyleColor(ImGuiCol_SliderGrab, ImVec4(0.50f, 0.10f, 0.15f, 0.90f));

        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 5.0f * uiScale);
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(10.0f * uiScale, 10.0f * uiScale));
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f * uiScale, 10.0f * uiScale));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 2.5f * uiScale);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(20.0f * uiScale, 20.0f * uiScale));
        ImGui::PushStyleVar(ImGuiStyleVar_GrabMinSize, 20.0f * uiScale);

        ImGuiViewport* viewport = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(viewport->WorkPos);
        ImGui::SetNextWindowSize(viewport->WorkSize);

        ImGuiWindowFlags window_flags =
            ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoScrollWithMouse;

        ImGui::Begin("MAJKA", &done, window_flags);
        ImGui::DrawPrettyBackground();
        ImGui::SetWindowFontScale(uiScale);

        ImGui::TextColored(ImVec4(0.78f, 0.20f, 0.24f, 1.0f), "MAJKA");
        ImGui::SameLine();
        ImGui::TextDisabled("BLOODBORNE LAUNCHER");
        ImGui::SameLine();
        ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMax().x - 210.0f * uiScale);
        ImGui::TextDisabled("%s", (EmulatorSettings.IsConnectedToNetwork() &&
                                   EmulatorSettings.IsShadNetEnabledSetting())
                                      ? "NETWORK ENABLED"
                                      : "NETWORK DISABLED");
        ImGui::Separator();

        const float navWidth = 190.0f * uiScale;
        ImGui::BeginChild("##majka_navigation",
                          ImVec2(navWidth, -ImGui::GetFrameHeightWithSpacing()), true);
        const auto navButton = [&](const char* label, MajkaPage page) {
            if (ImGui::Selectable(label, majkaPage == page, 0, ImVec2(0, 42.0f * uiScale))) {
                majkaPage = page;
                if (page == MajkaPage::Overrides)
                    MajkaLoadOverrides();
            }
        };
        navButton("HOME", MajkaPage::Home);
        navButton("GAMES", MajkaPage::Games);
        navButton("PROFILES", MajkaPage::Profiles);
        navButton("NETWORK", MajkaPage::Network);
        navButton("HOST OVERRIDE", MajkaPage::Overrides);
        navButton("SETTINGS", MajkaPage::Settings);
        ImGui::Separator();
        if (ImGui::Button("Exit", ImVec2(-1, 0)))
            ImGui::OpenPopup("Confirm Exit");
        ImGui::EndChild();

        ImGui::SameLine();
        ImGui::BeginChild("##majka_content", ImVec2(0, -ImGui::GetFrameHeightWithSpacing()), true);
        switch (majkaPage) {
        case MajkaPage::Home:
            DrawMajkaHomePage();
            break;
        case MajkaPage::Games:
            ImGui::Text("GAME LIBRARY");
            ImGui::Separator();
            SetGameIcons(gameIcons);
            break;
        case MajkaPage::Profiles:
            DrawMajkaProfilesPage();
            break;
        case MajkaPage::Network:
            DrawMajkaNetworkPage();
            break;
        case MajkaPage::Overrides:
            DrawMajkaOverridesPage();
            break;
        case MajkaPage::Settings:
            ImGui::Text("EMULATOR SETTINGS");
            ImGui::Separator();
            if (ImGui::Button("Open detailed settings")) {
                EmulatorSettings.SetBigPictureScale(static_cast<int>(uiScale * 1000));
                EmulatorSettings.Save();
                settingsWindow.Prepare();
                showSettings = true;
            }
            break;
        }
        ImGui::EndChild();

        ImGui::Separator();
        ImGui::SetNextItemWidth(230.0f * uiScale);
        if (ImGui::IsWindowAppearing())
            sliderScale = uiScale;
        ImGui::SliderFloat("UI Scale", &sliderScale, 0.75f, 1.5f);
        if (ImGui::IsItemDeactivatedAfterEdit())
            uiScale = sliderScale;
        ImGui::SameLine();
        ImGui::TextDisabled("MAJKA  •  LIGHTWEIGHT BLOODBORNE LAUNCHER");

        ImVec2 center = ImGui::GetMainViewport()->GetCenter();
        ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
        if (ImGui::BeginPopupModal("Confirm Exit", NULL, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::Text("This will exit Majka / shadPS4!\nAre you sure?");
            ImGui::Separator();

            if (ImGui::Button("OK", ImVec2(120 * uiScale, 0))) {
                ImGui::CloseCurrentPopup();
                done = true;
            }
            ImGui::SameLine();

            if (ImGui::Button("Cancel", ImVec2(120 * uiScale, 0))) {
                ImGui::CloseCurrentPopup();
            }

            if (ImGui::IsWindowAppearing()) {
                ImGui::SetItemDefaultFocus();
            }

            ImGui::EndPopup();
        }

        if (showSettings) {
            settingsWindow.DrawSettings(&showSettings, applySettings);
        }

        ImGui::PopStyleVar(8);
        ImGui::PopStyleColor(5);
        ImGui::End();
        ImGui::Render();
        SDL_SetRenderDrawColor(renderer, 100, 100, 100, 255);
        SDL_RenderClear(renderer);
        ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);
        SDL_RenderPresent(renderer);
    }

    if (majkaNetTestThread.joinable())
        majkaNetTestThread.join();
    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    SDL_DestroyRenderer(renderer);
    renderer = nullptr;
    SDL_DestroyWindow(window);
    SDL_Quit();

    EmulatorSettings.SetBigPictureScale(static_cast<int>(uiScale * 1000));
    EmulatorSettings.Save();

    if (runEbootPath != "") {
        auto* emulator = Common::Singleton<Core::Emulator>::Instance();
        emulator->executableName = executableName;
        if (sameProcess) {
            emulator->Run(runEbootPath);
        } else {
            emulator->Relaunch(
                {"--log-append", "--game", Common::FS::PathToUTF8String(runEbootPath)});
        }
    }
}

} // namespace BigPictureMode
