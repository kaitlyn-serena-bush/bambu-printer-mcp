#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <sstream>
#include <string>
#include <sys/stat.h>
#if !defined(__APPLE__) && !defined(_WIN32)
#include <pwd.h>
#include <unistd.h>
#endif
#include <thread>

// This small adapter intentionally mirrors the public C++ ABI declarations
// used by Bambu Studio's optional networking plug-in.  The plug-in is loaded
// at runtime, so the MCP remains usable on machines without Bambu Studio.
namespace BBL {

using OnLocalConnectedFn = std::function<void(int, std::string, std::string)>;
using OnUpdateStatusFn = std::function<void(int, int, std::string)>;
using WasCancelledFn = std::function<bool()>;

struct PrintParams {
    std::string dev_id;
    std::string task_name;
    std::string project_name;
    std::string preset_name;
    std::string filename;
    std::string config_filename;
    int plate_index = 0;
    std::string ftp_folder;
    std::string ftp_file;
    std::string ftp_file_md5;
    std::string nozzle_mapping;
    std::string ams_mapping;
    std::string ams_mapping2;
    std::string ams_mapping_info;
    std::string nozzles_info;
    std::string connection_type;
    std::string comments;
    int origin_profile_id = 0;
    int stl_design_id = 0;
    std::string origin_model_id;
    std::string print_type;
    std::string dst_file;
    std::string dev_name;
    std::string dev_ip;
    bool use_ssl_for_ftp = true;
    bool use_ssl_for_mqtt = true;
    std::string username;
    std::string password;
    bool task_bed_leveling = true;
    bool task_flow_cali = true;
    bool task_vibration_cali = true;
    bool task_layer_inspect = false;
    bool task_record_timelapse = false;
    bool task_timelapse_use_internal = false;
    bool task_use_ams = true;
    std::string task_bed_type;
    std::string extra_options;
    int auto_bed_leveling = 0;
    int auto_flow_cali = 0;
    int auto_offset_cali = 0;
    int extruder_cali_manual_mode = -1;
    bool task_ext_change_assist = false;
    bool try_emmc_print = true;
    std::string svc_context;
    std::string slicer_uid;
    std::string queue_plate_id;
};

} // namespace BBL

namespace {

using FtErr = int;
struct FT_TunnelHandle;
using FtAbiVersionFn = int (*)();
using FtTunnelCreateFn = FtErr (*)(const char *, FT_TunnelHandle **);
using FtTunnelSyncConnectFn = FtErr (*)(FT_TunnelHandle *);
using FtTunnelReleaseFn = void (*)(FT_TunnelHandle *);

using CreateAgentFn = void *(*)(std::string);
using DestroyAgentFn = int (*)(void *);
using InitLogFn = int (*)(void *);
using SetConfigDirFn = int (*)(void *, std::string);
using SetCertFileFn = int (*)(void *, std::string, std::string);
using SetCountryCodeFn = int (*)(void *, std::string);
using StartFn = int (*)(void *);
using SetLocalConnectFn = int (*)(void *, BBL::OnLocalConnectedFn);
using SetPrinterConnectedFn = int (*)(void *, std::function<void(std::string)>);
using SetMessageFn = int (*)(void *, std::function<void(std::string, std::string)>);
using SetLocalMessageFn = int (*)(void *, std::function<void(std::string, std::string)>);
using SetQueueOnMainFn = int (*)(void *, std::function<void(std::function<void()>)>);
using ConnectPrinterFn = int (*)(void *, std::string, std::string, std::string, std::string, bool);
using SendMessageToPrinterFn = int (*)(void *, std::string, std::string, int, int);
using InstallDeviceCertFn = void (*)(void *, std::string, bool);
using UpdateCertFn = int (*)(void *);
using StartLocalPrintFn = int (*)(void *, BBL::PrintParams, BBL::OnUpdateStatusFn, BBL::WasCancelledFn);
// Cloud route: the signed-in session Bambu Studio keeps in its settings folder.
using SetExtraHttpHeaderFn = int (*)(void *, std::map<std::string, std::string>);
using SetOnServerConnectedFn = int (*)(void *, std::function<void(int, int)>);
using ConnectServerFn = int (*)(void *);
using IsUserLoginFn = bool (*)(void *);
using SetUserSelectedMachineFn = int (*)(void *, std::string);
using SendMessageFn = int (*)(void *, std::string, std::string, int, int);
using StartPrintFn = int (*)(void *, BBL::PrintParams, BBL::OnUpdateStatusFn, BBL::WasCancelledFn, std::function<bool(int, std::string)>);
using StartSendGcodeToSdcardFn = int (*)(void *, BBL::PrintParams, BBL::OnUpdateStatusFn, BBL::WasCancelledFn, std::function<bool(int, std::string)>);
#if defined(_WIN32)
using GetVersionFn = std::string (*)();
#endif

std::mutex output_mutex;

void outputLine(const std::string &line) {
    std::lock_guard<std::mutex> lock(output_mutex);
    std::cout << line << std::endl;
}

// End a one-shot run once the plug-in's own cleanup (destroy_agent) is done.
// Its worker threads can outlive that cleanup; process-exit destructors and
// dlclose then crashed successful command, upload and probe runs with SIGSEGV
// on Linux. Flush the protocol output and let the OS reclaim the rest.
[[noreturn]] void exitNow(int code) {
    std::cout.flush();
    std::cerr.flush();
#if defined(_WIN32)
    // _Exit still unloads DLLs on Windows, and the plug-in's worker threads
    // crashed there (0xC0000409) after the result was reported.
    TerminateProcess(GetCurrentProcess(), static_cast<UINT>(code));
#endif
    std::_Exit(code);
}

std::string envOr(const char *name, const std::string &fallback = {}) {
    const char *value = std::getenv(name);
    return value && *value ? std::string(value) : fallback;
}

bool isRegularFile(const std::string &path);

#if defined(_WIN32)
// The plug-in and its callers exchange UTF-8 std::string paths; Win32 loading
// and file checks need UTF-16.
std::wstring widen(const std::string &text) {
    if (text.empty()) return {};
    const int length = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (length <= 0) return std::wstring(text.begin(), text.end());
    std::wstring wide(static_cast<size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(), length);
    return wide;
}

std::string lastErrorText(DWORD code = GetLastError()) {
    if (code == 0) return {};
    char buffer[512] = {};
    const DWORD length = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code,
                                        MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT), buffer, sizeof(buffer), nullptr);
    std::string text(buffer, length);
    while (!text.empty() && (text.back() == '\r' || text.back() == '\n' || text.back() == ' ' || text.back() == '.')) text.pop_back();
    return "error " + std::to_string(code) + (text.empty() ? std::string() : ": " + text);
}

std::string directoryOf(const std::string &path) {
    const std::string::size_type slash = path.find_last_of("\\/");
    return slash == std::string::npos ? std::string(".") : path.substr(0, slash);
}

// Load a library by full path. Its own directory is searched for the DLLs it
// imports, so the plug-in finds the libraries Bambu Studio installs beside it.
HMODULE loadLibraryAt(const std::string &path) {
    return LoadLibraryExW(widen(path).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
}
#endif

bool isRegularFile(const std::string &path) {
#if defined(_WIN32)
    const DWORD attributes = GetFileAttributesW(widen(path).c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
#else
    struct stat fileStat {};
    return stat(path.c_str(), &fileStat) == 0 && S_ISREG(fileStat.st_mode);
#endif
}

std::string homeDir() {
#if defined(__APPLE__)
    return envOr("HOME", "/Users/Shared");
#elif defined(_WIN32)
    // Match Node's os.homedir(), which reads USERPROFILE.
    return envOr("USERPROFILE", "C:\\Users\\Public");
#else
    // Match Node's os.homedir() so the server and helper agree without HOME.
    const std::string home = envOr("HOME");
    if (!home.empty()) return home;
    const passwd *entry = getpwuid(getuid());
    return entry && entry->pw_dir ? std::string(entry->pw_dir) : std::string("/");
#endif
}

#if defined(__APPLE__)
std::string defaultPluginPath() {
    // Bambu Connect ships the current X2D networking plug-in. Prefer it when
    // present; older Bambu Studio installations remain a compatible fallback.
    const std::string connectPlugin =
        "/Applications/Bambu Connect.app/Contents/Resources/app.asar.unpacked/plugins/plugins-mac/libbambu_networking.dylib";
    if (isRegularFile(connectPlugin)) return connectPlugin;
    return homeDir() + "/Library/Application Support/BambuStudio/plugins/libbambu_networking.dylib";
}

std::string defaultConfigDir() {
    return envOr("BAMBU_NATIVE_CONFIG_DIR", homeDir() + "/Library/Application Support/BambuStudio");
}

std::string defaultCertDir() {
    return envOr("BAMBU_NATIVE_CERT_DIR", "/Applications/BambuStudio.app/Contents/Resources/cert");
}
#elif defined(_WIN32)
// Windows borrows Bambu Studio's own installation, as macOS does. The server
// passes the resolved paths explicitly; these defaults serve direct use and
// mirror bambuNativeWindowsPaths() in src/bambu-native.ts.
std::string studioDataDir() {
    return envOr("APPDATA", homeDir() + "\\AppData\\Roaming") + "\\BambuStudio";
}

std::string defaultPluginPath() {
    return studioDataDir() + "\\plugins\\bambu_networking.dll";
}

std::string defaultConfigDir() {
    return envOr("BAMBU_NATIVE_CONFIG_DIR", studioDataDir());
}

std::string defaultCertDir() {
    const std::string programFiles = envOr("ProgramW6432", envOr("ProgramFiles", "C:\\Program Files"));
    return envOr("BAMBU_NATIVE_CERT_DIR", programFiles + "\\Bambu Studio\\resources\\cert");
}
#else
// Linux has no application bundle to borrow from. The setup script installs a
// pinned plug-in and certificates under one private directory. The server
// passes the resolved paths explicitly; these defaults only serve direct use
// and mirror bambuNativeManagedPaths() in src/bambu-native.ts.
std::string nativeHomeDir() {
    const std::string configured = envOr("BAMBU_NATIVE_HOME");
    if (!configured.empty()) return configured;
    return envOr("XDG_CONFIG_HOME", homeDir() + "/.config") + "/bambu-printer-mcp/bambu-native";
}

std::string defaultPluginPath() {
    // Only the pinned plug-in: Bambu Studio's own copy auto-updates and its
    // PrintParams layout is not checked against this helper.
    return nativeHomeDir() + "/plugins/libbambu_networking.so";
}

std::string defaultConfigDir() {
    return envOr("BAMBU_NATIVE_CONFIG_DIR", nativeHomeDir() + "/config");
}

std::string defaultCertDir() {
    return envOr("BAMBU_NATIVE_CERT_DIR", nativeHomeDir() + "/cert");
}
#endif

#if defined(_WIN32)
template <typename T>
T requiredSymbol(void *handle, const char *name) {
    const FARPROC raw = GetProcAddress(static_cast<HMODULE>(handle), name);
    if (!raw) {
        throw std::runtime_error(std::string("missing native symbol ") + name + ": " + lastErrorText());
    }
    return reinterpret_cast<T>(raw);
}
#else
void *symbol(void *handle, const char *name) {
    return dlsym(handle, name);
}

template <typename T>
T requiredSymbol(void *handle, const char *name) {
    dlerror();
    void *raw = symbol(handle, name);
    const char *error = dlerror();
    if (!raw || error) {
        throw std::runtime_error(std::string("missing native symbol ") + name +
                                 (error ? std::string(": ") + error : std::string()));
    }
    return reinterpret_cast<T>(raw);
}
#endif

struct NativeApi {
    void *handle = nullptr;
    CreateAgentFn createAgent = nullptr;
    DestroyAgentFn destroyAgent = nullptr;
    InitLogFn initLog = nullptr;
    SetConfigDirFn setConfigDir = nullptr;
    SetCertFileFn setCertFile = nullptr;
    SetCountryCodeFn setCountryCode = nullptr;
    StartFn start = nullptr;
    SetLocalConnectFn setLocalConnect = nullptr;
    SetPrinterConnectedFn setPrinterConnected = nullptr;
    SetMessageFn setMessage = nullptr;
    SetLocalMessageFn setLocalMessage = nullptr;
    SetQueueOnMainFn setQueueOnMain = nullptr;
    ConnectPrinterFn connectPrinter = nullptr;
    SendMessageToPrinterFn sendMessageToPrinter = nullptr;
    InstallDeviceCertFn installDeviceCert = nullptr;
    UpdateCertFn updateCert = nullptr;
    StartLocalPrintFn startLocalPrint = nullptr;
    FtAbiVersionFn ftAbiVersion = nullptr;
    FtTunnelCreateFn ftTunnelCreate = nullptr;
    FtTunnelSyncConnectFn ftTunnelSyncConnect = nullptr;
    FtTunnelReleaseFn ftTunnelRelease = nullptr;
    StartSendGcodeToSdcardFn startSendGcodeToSdcard = nullptr;
#if defined(_WIN32)
    GetVersionFn getVersion = nullptr;
#endif

    ~NativeApi() {
#if defined(_WIN32)
        if (handle) FreeLibrary(static_cast<HMODULE>(handle));
#else
        if (handle) dlclose(handle);
#endif
    }
};

NativeApi loadApi() {
    const std::string plugin = envOr("BAMBU_NATIVE_PLUGIN", defaultPluginPath());
#if defined(_WIN32)
    // The plug-in opens BambuSource.dll by name for the file tunnel; make its
    // own directory part of the search path before anything is loaded.
    SetDllDirectoryW(widen(directoryOf(plugin)).c_str());
    void *handle = loadLibraryAt(plugin);
    if (!handle) {
        throw std::runtime_error("could not load Bambu networking plug-in: " + plugin + " (" + lastErrorText() + ")");
    }
#else
    void *handle = dlopen(plugin.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        const char *error = dlerror();
        throw std::runtime_error("could not load Bambu networking plug-in: " + plugin +
                                 (error ? std::string(" (") + error + ")" : std::string()));
    }
#endif

    NativeApi api;
    api.handle = handle;
    api.createAgent = requiredSymbol<CreateAgentFn>(handle, "bambu_network_create_agent");
    api.destroyAgent = requiredSymbol<DestroyAgentFn>(handle, "bambu_network_destroy_agent");
    api.initLog = requiredSymbol<InitLogFn>(handle, "bambu_network_init_log");
    api.setConfigDir = requiredSymbol<SetConfigDirFn>(handle, "bambu_network_set_config_dir");
    api.setCertFile = requiredSymbol<SetCertFileFn>(handle, "bambu_network_set_cert_file");
    api.setCountryCode = requiredSymbol<SetCountryCodeFn>(handle, "bambu_network_set_country_code");
    api.start = requiredSymbol<StartFn>(handle, "bambu_network_start");
    api.setLocalConnect = requiredSymbol<SetLocalConnectFn>(handle, "bambu_network_set_on_local_connect_fn");
    api.setPrinterConnected = requiredSymbol<SetPrinterConnectedFn>(handle, "bambu_network_set_on_printer_connected_fn");
    api.setMessage = requiredSymbol<SetMessageFn>(handle, "bambu_network_set_on_message_fn");
    api.setLocalMessage = requiredSymbol<SetLocalMessageFn>(handle, "bambu_network_set_on_local_message_fn");
    api.setQueueOnMain = requiredSymbol<SetQueueOnMainFn>(handle, "bambu_network_set_queue_on_main_fn");
    api.connectPrinter = requiredSymbol<ConnectPrinterFn>(handle, "bambu_network_connect_printer");
    api.sendMessageToPrinter = requiredSymbol<SendMessageToPrinterFn>(handle, "bambu_network_send_message_to_printer");
    api.installDeviceCert = requiredSymbol<InstallDeviceCertFn>(handle, "bambu_network_install_device_cert");
    api.updateCert = requiredSymbol<UpdateCertFn>(handle, "bambu_network_update_cert");
    api.startLocalPrint = requiredSymbol<StartLocalPrintFn>(handle, "bambu_network_start_local_print");
    api.startSendGcodeToSdcard = requiredSymbol<StartSendGcodeToSdcardFn>(handle, "bambu_network_start_send_gcode_to_sdcard");
    api.ftAbiVersion = requiredSymbol<FtAbiVersionFn>(handle, "ft_abi_version");
    api.ftTunnelCreate = requiredSymbol<FtTunnelCreateFn>(handle, "ft_tunnel_create");
    api.ftTunnelSyncConnect = requiredSymbol<FtTunnelSyncConnectFn>(handle, "ft_tunnel_sync_connect");
    api.ftTunnelRelease = requiredSymbol<FtTunnelReleaseFn>(handle, "ft_tunnel_release");
#if defined(_WIN32)
    api.getVersion = requiredSymbol<GetVersionFn>(handle, "bambu_network_get_version");
#endif
    return api;
}

#if defined(_WIN32)
// Bambu Studio updates its own plug-in copy. PrintParams is passed by value, so
// a build with another layout would corrupt memory: accept only the release
// lines whose bambu_networking.hpp matches the struct above, unless the caller
// explicitly opts in. Mirrors BAMBU_NATIVE_WINDOWS_PLUGIN_LINES in the server.
const char *const checkedPluginLines[] = {"02.09.01.", "02.09.02."};

std::string checkedPluginVersion(const NativeApi &api) {
    const std::string version = api.getVersion();
    if (envOr("BAMBU_NATIVE_ALLOW_UNPINNED_PLUGIN") == "1") return version;
    for (const char *line : checkedPluginLines) {
        if (version.rfind(line, 0) == 0) return version;
    }
    throw std::runtime_error("Bambu networking plug-in " + (version.empty() ? std::string("<unknown>") : version) +
                             " has not been checked against this helper (checked: 02.09.01.x, 02.09.02.x); "
                             "set BAMBU_NATIVE_ALLOW_UNPINNED_PLUGIN=1 only after verifying its PrintParams layout");
}
#endif

std::string localUrl(const std::string &host, const std::string &token) {
    return "bambu:///local/" + host + "?port=6000&user=bblp&passwd=" + token;
}

struct LocalConnectionState {
    std::mutex mutex;
    std::condition_variable cv;
    bool resolved = false;
    bool ok = false;
    int status = -1;
    std::string message;
};

bool boolEnv(const char *name, bool fallback);

void runProbe(NativeApi &api) {
    const std::string host = envOr("BAMBU_NATIVE_HOST");
    const std::string token = envOr("BAMBU_NATIVE_ACCESS_CODE");
    if (host.empty() || token.empty()) {
        throw std::runtime_error("BAMBU_NATIVE_HOST and BAMBU_NATIVE_ACCESS_CODE are required for --probe");
    }

    // Avoid calling the C++ string-returning symbol in the probe. The tunnel
    // API is C ABI and is the only part needed to verify the X2D route.
    const std::string configDir = defaultConfigDir();
    const std::string certDir = defaultCertDir();
    const std::string certFile = envOr("BAMBU_NATIVE_CERT_FILE", "slicer_base64.cer");
    void *agent = api.createAgent(configDir);
    if (!agent) throw std::runtime_error("bambu_network_create_agent returned null in probe");
    int agentResult = api.setConfigDir(agent, configDir);
    if (agentResult == 0) agentResult = api.initLog(agent);
    if (agentResult == 0) agentResult = api.setCertFile(agent, certDir, certFile);
    if (agentResult == 0) agentResult = api.setCountryCode(agent, envOr("BAMBU_NATIVE_COUNTRY", "US"));
    if (agentResult == 0) agentResult = api.start(agent);
    const std::string version = "plugin-loaded";
    const int abi = api.ftAbiVersion();
    FT_TunnelHandle *tunnel = nullptr;
    const FtErr createResult = api.ftTunnelCreate(localUrl(host, token).c_str(), &tunnel);
    if (createResult != 0 || !tunnel) {
        outputLine("probe=failed stage=tunnel_create result=" + std::to_string(createResult));
        api.destroyAgent(agent);
        exitNow(22);
    }

    const FtErr connectResult = api.ftTunnelSyncConnect(tunnel);
    api.ftTunnelRelease(tunnel);
    api.destroyAgent(agent);
    outputLine("probe=local_tunnel version=" + version + " ft_abi=" + std::to_string(abi) +
               " connect_result=" + std::to_string(connectResult));
    if (connectResult != 0) exitNow(22);
}

void runMqttProbe(NativeApi &api) {
    const std::string host = envOr("BAMBU_NATIVE_HOST");
    const std::string token = envOr("BAMBU_NATIVE_ACCESS_CODE");
    const std::string serial = envOr("BAMBU_NATIVE_SERIAL");
    if (host.empty() || token.empty() || serial.empty()) {
        throw std::runtime_error("BAMBU_NATIVE_HOST, BAMBU_NATIVE_ACCESS_CODE, and BAMBU_NATIVE_SERIAL are required for --probe-mqtt");
    }

    const std::string configDir = defaultConfigDir();
    const std::string certDir = defaultCertDir();
    const std::string certFile = envOr("BAMBU_NATIVE_CERT_FILE", "slicer_base64.cer");
    void *agent = api.createAgent(configDir);
    if (!agent) throw std::runtime_error("bambu_network_create_agent returned null in MQTT probe");
    const auto destroyAgent = [&]() { api.destroyAgent(agent); };

    int result = api.setConfigDir(agent, configDir);
    if (result == 0) result = api.initLog(agent);
    if (result == 0) result = api.setCertFile(agent, certDir, certFile);
    if (result == 0) result = api.setCountryCode(agent, envOr("BAMBU_NATIVE_COUNTRY", "US"));
    if (result == 0) result = api.start(agent);
    if (result != 0) {
        destroyAgent();
        throw std::runtime_error("MQTT probe setup failed: " + std::to_string(result));
    }
    result = api.setQueueOnMain(agent, [](std::function<void()> callback) {
        if (callback) callback();
    });
    if (result != 0) {
        destroyAgent();
        throw std::runtime_error("set_queue_on_main_fn failed in MQTT probe: " + std::to_string(result));
    }

    auto localConnection = std::make_shared<LocalConnectionState>();
    // Bambu Studio installs the printer's application certificate after the
    // networking plug-in reports the printer connected. Without this call the
    // plug-in can upload to eMMC but cannot encrypt the project_file command
    // and returns -4030 (missing device_pub_key_map).
    const int printerCallbackResult = api.setPrinterConnected(
        agent,
        [agent, serial, &api](std::string devId) {
            if (devId.empty() || devId == serial) {
                api.installDeviceCert(agent, serial, boolEnv("BAMBU_NATIVE_LAN_ONLY", true));
                outputLine("native_install_device_cert dev=" + serial);
            }
        });
    if (printerCallbackResult != 0) {
        destroyAgent();
        throw std::runtime_error("set_on_printer_connected_fn failed: " + std::to_string(printerCallbackResult));
    }
    const int messageCallbackResult = api.setMessage(
        agent,
        [agent, serial, &api](std::string devId, std::string message) {
            outputLine("native_message dev=" + devId + " msg=" + message);
            if (message == "wait_info" && (devId.empty() || devId == serial)) {
                api.installDeviceCert(agent, serial, boolEnv("BAMBU_NATIVE_LAN_ONLY", true));
                outputLine("native_install_device_cert dev=" + serial + " stage=wait_info");
            }
        });
    if (messageCallbackResult != 0) {
        destroyAgent();
        throw std::runtime_error("set_on_message_fn failed in MQTT probe: " + std::to_string(messageCallbackResult));
    }
    const int localMessageCallbackResult = api.setLocalMessage(
        agent,
        [agent, serial, &api](std::string devId, std::string message) {
            if (message == "wait_info" && (devId.empty() || devId == serial)) {
                outputLine("native_local_message dev=" + devId + " msg=wait_info");
                api.installDeviceCert(agent, serial, boolEnv("BAMBU_NATIVE_LAN_ONLY", true));
                outputLine("native_install_device_cert dev=" + serial + " stage=wait_info");
            }
        });
    if (localMessageCallbackResult != 0) {
        destroyAgent();
        throw std::runtime_error("set_on_local_message_fn failed in MQTT probe: " + std::to_string(localMessageCallbackResult));
    }
    result = api.updateCert(agent);
    outputLine("native_update_cert result=" + std::to_string(result));
    const int callbackResult = api.setLocalConnect(agent, [localConnection, serial](int status, std::string devId, std::string message) {
        outputLine("mqtt_probe_connect status=" + std::to_string(status) + " dev=" + devId + " msg=" + message);
        if (!devId.empty() && devId != serial) return;
        {
            std::lock_guard<std::mutex> lock(localConnection->mutex);
            localConnection->resolved = true;
            localConnection->ok = status == 0;
            localConnection->status = status;
            localConnection->message = std::move(message);
        }
        localConnection->cv.notify_all();
    });
    if (callbackResult != 0) {
        destroyAgent();
        throw std::runtime_error("set_on_local_connect_fn failed in MQTT probe: " + std::to_string(callbackResult));
    }
    result = api.connectPrinter(agent, serial, host, "bblp", token, true);
    if (result != 0) {
        destroyAgent();
        throw std::runtime_error("connect_printer failed in MQTT probe: " + std::to_string(result));
    }

    std::unique_lock<std::mutex> lock(localConnection->mutex);
    const bool resolved = localConnection->cv.wait_for(
        lock,
        std::chrono::seconds(10),
        [&localConnection]() { return localConnection->resolved; });
    if (!resolved) {
        lock.unlock();
        destroyAgent();
        throw std::runtime_error("MQTT probe timed out waiting for local-connect callback");
    }
    const int status = localConnection->status;
    const std::string message = localConnection->message;
    const bool ok = localConnection->ok;
    lock.unlock();
    destroyAgent();
    outputLine("probe=mqtt status=" + std::to_string(status) +
               (message.empty() ? std::string{} : " message=" + message));
    exitNow(ok ? 0 : 21);
}

std::string bedTypeForNative(const std::string &bedType) {
    if (bedType == "textured_plate" || bedType == "pte") return "pte";
    if (bedType == "cool_plate" || bedType == "pc") return "pc";
    if (bedType == "engineering_plate" || bedType == "pe") return "pe";
    if (bedType == "hot_plate" || bedType == "pei") return "pei";
    if (bedType == "supertack_plate" || bedType == "suprtack") return "suprtack";
    return bedType;
}

int intEnv(const char *name, int fallback) {
    const std::string value = envOr(name);
    if (value.empty()) return fallback;
    try {
        return std::stoi(value);
    } catch (...) {
        return fallback;
    }
}

bool boolEnv(const char *name, bool fallback) {
    const std::string value = envOr(name);
    if (value.empty()) return fallback;
    return value == "1" || value == "true" || value == "TRUE" || value == "yes";
}

// The job description shared by the LAN and cloud routes.
BBL::PrintParams printParamsFromEnv(const std::string &serial, const std::string &host,
                                    const std::string &token, const std::string &file) {
    BBL::PrintParams params;
    const std::string projectName = envOr("BAMBU_NATIVE_PROJECT_NAME", "native-mcp-job");
    params.dev_id = serial;
    params.task_name = envOr("BAMBU_NATIVE_TASK_NAME", projectName);
    params.project_name = projectName;
    params.preset_name = envOr("BAMBU_NATIVE_PRESET_NAME", projectName + "_plate_1");
    params.filename = file;
    params.dst_file = envOr("BAMBU_NATIVE_DST_FILE");
    params.config_filename = envOr("BAMBU_NATIVE_CONFIG_FILE", file);
    params.plate_index = intEnv("BAMBU_NATIVE_PLATE_INDEX", 1);
    params.nozzle_mapping = envOr("BAMBU_NATIVE_NOZZLE_MAPPING");
    params.ams_mapping = envOr("BAMBU_NATIVE_AMS_MAPPING");
    params.ams_mapping2 = envOr("BAMBU_NATIVE_AMS_MAPPING2");
    params.ams_mapping_info = envOr("BAMBU_NATIVE_AMS_MAPPING_INFO");
    params.nozzles_info = envOr("BAMBU_NATIVE_NOZZLES_INFO");
    params.connection_type = "lan";
    params.dev_ip = host;
    params.use_ssl_for_ftp = true;
    params.use_ssl_for_mqtt = true;
    params.username = "bblp";
    params.password = token;
    params.task_bed_leveling = boolEnv("BAMBU_NATIVE_BED_LEVELING", true);
    params.task_flow_cali = boolEnv("BAMBU_NATIVE_FLOW_CALIBRATION", true);
    params.task_vibration_cali = boolEnv("BAMBU_NATIVE_VIBRATION_CALIBRATION", true);
    params.task_layer_inspect = boolEnv("BAMBU_NATIVE_LAYER_INSPECT", false);
    params.task_record_timelapse = boolEnv("BAMBU_NATIVE_TIMELAPSE", false);
    params.task_timelapse_use_internal = boolEnv("BAMBU_NATIVE_TIMELAPSE_INTERNAL", false);
    params.task_use_ams = boolEnv("BAMBU_NATIVE_USE_AMS", true);
    params.task_bed_type = bedTypeForNative(envOr("BAMBU_NATIVE_BED_TYPE", "textured_plate"));
    params.auto_bed_leveling = intEnv("BAMBU_NATIVE_AUTO_BED_LEVELING", 0);
    params.auto_flow_cali = intEnv("BAMBU_NATIVE_AUTO_FLOW_CALI", 0);
    params.auto_offset_cali = intEnv("BAMBU_NATIVE_AUTO_OFFSET_CALI", 0);
    params.extruder_cali_manual_mode = intEnv("BAMBU_NATIVE_EXTRUDER_CALI_MANUAL_MODE", -1);
    params.task_ext_change_assist = boolEnv("BAMBU_NATIVE_EXTERNAL_CHANGE_ASSIST", false);
    params.try_emmc_print = boolEnv("BAMBU_NATIVE_TRY_EMMC_PRINT", true);
    params.print_type = envOr("BAMBU_NATIVE_PRINT_TYPE", "from_normal");
    return params;
}

void requestPrinterState(NativeApi &api, void *agent, const std::string &serial) {
    const int pushAll = api.sendMessageToPrinter(
        agent,
        serial,
        R"({"pushing":{"sequence_id":"1","command":"pushall","version":1,"push_target":1}})",
        0,
        0);
    outputLine("native_request command=pushall result=" + std::to_string(pushAll));

    const int version = api.sendMessageToPrinter(
        agent,
        serial,
        R"({"info":{"sequence_id":"2","command":"get_version"}})",
        1,
        0);
    outputLine("native_request command=get_version result=" + std::to_string(version));

    const int accessCode = api.sendMessageToPrinter(
        agent,
        serial,
        R"({"system":{"sequence_id":"3","command":"get_access_code"}})",
        0,
        0);
    outputLine("native_request command=get_access_code result=" + std::to_string(accessCode));
}

enum class NativeOperation {
    Print,
    Upload,
    Command,
    AuthorizedCommand,
};

void runOperation(NativeApi &api, NativeOperation operation) {
    const bool uploadOnly = operation == NativeOperation::Upload;
    const bool commandOnly = operation == NativeOperation::Command || operation == NativeOperation::AuthorizedCommand;
    const bool needsAuthorization = operation == NativeOperation::Print || operation == NativeOperation::AuthorizedCommand;
    const char *confirmation = commandOnly ? "BAMBU_NATIVE_COMMAND_CONFIRM" :
                               uploadOnly ? "BAMBU_NATIVE_UPLOAD_CONFIRM" : "BAMBU_NATIVE_CONFIRM";
    if (envOr(confirmation) != "1") {
        throw std::runtime_error(std::string("refusing native ") +
                                 (commandOnly ? "command" : uploadOnly ? "upload" : "print") +
                                 " without " + confirmation + "=1");
    }

    const std::string host = envOr("BAMBU_NATIVE_HOST");
    const std::string token = envOr("BAMBU_NATIVE_ACCESS_CODE");
    const std::string serial = envOr("BAMBU_NATIVE_SERIAL");
    const std::string file = envOr("BAMBU_NATIVE_FILE");
    const std::string commandJson = envOr("BAMBU_NATIVE_COMMAND_JSON");
    if (host.empty() || token.empty() || serial.empty() ||
        (commandOnly ? commandJson.empty() : file.empty())) {
        throw std::runtime_error(std::string("native ") +
                                 (commandOnly ? "command" : uploadOnly ? "upload" : "print") +
                                 (commandOnly ? " requires host, access code, serial, and command JSON" :
                                                " requires host, access code, serial, and file"));
    }
    if (!commandOnly && !isRegularFile(file)) {
        throw std::runtime_error(std::string("native ") + (uploadOnly ? "upload" : "print") +
                                 " file is not readable: " + file);
    }

    const std::string configDir = defaultConfigDir();
    const std::string certDir = defaultCertDir();
    const std::string certFile = envOr("BAMBU_NATIVE_CERT_FILE", "slicer_base64.cer");
    const std::string country = envOr("BAMBU_NATIVE_COUNTRY", "US");

    void *agent = api.createAgent(configDir);
    if (!agent) throw std::runtime_error("bambu_network_create_agent returned null");
    const auto destroyAgent = [&]() { api.destroyAgent(agent); };

    const auto authorizeDispatch = [&](int attempt) {
        if (!needsAuthorization) return;
        // Connection/certificate setup and retries can outlive the original
        // preflight. The parent owns the shared safety parser and must approve
        // fresh state at this exact dispatch boundary, on every attempt.
        outputLine("native_dispatch_request=" + std::to_string(attempt));
        std::string authorization;
        if (!std::getline(std::cin, authorization) ||
            authorization != "native_dispatch_authorized=" + std::to_string(attempt)) {
            destroyAgent();
            throw std::runtime_error("native dispatch authorization was missing or rejected");
        }
    };

    int result = api.setConfigDir(agent, configDir);
    if (result != 0) { destroyAgent(); throw std::runtime_error("set_config_dir failed: " + std::to_string(result)); }
    result = api.initLog(agent);
    if (result != 0) { destroyAgent(); throw std::runtime_error("init_log failed: " + std::to_string(result)); }
    result = api.setCertFile(agent, certDir, certFile);
    if (result != 0) { destroyAgent(); throw std::runtime_error("set_cert_file failed: " + std::to_string(result)); }
    result = api.setCountryCode(agent, country);
    if (result != 0) { destroyAgent(); throw std::runtime_error("set_country_code failed: " + std::to_string(result)); }
    result = api.start(agent);
    if (result != 0) { destroyAgent(); throw std::runtime_error("network start failed: " + std::to_string(result)); }

    result = api.setQueueOnMain(agent, [](std::function<void()> callback) {
        if (callback) callback();
    });
    if (result != 0) { destroyAgent(); throw std::runtime_error("set_queue_on_main_fn failed: " + std::to_string(result)); }

    auto localConnection = std::make_shared<LocalConnectionState>();
    const int printerCallbackResult = api.setPrinterConnected(
        agent,
        [agent, serial, &api](std::string devId) {
            if (devId.empty() || devId == serial) {
                api.installDeviceCert(agent, serial, boolEnv("BAMBU_NATIVE_LAN_ONLY", true));
                outputLine("native_install_device_cert dev=" + serial + " stage=printer_connected");
            }
        });
    if (printerCallbackResult != 0) {
        destroyAgent();
        throw std::runtime_error("set_on_printer_connected_fn failed: " + std::to_string(printerCallbackResult));
    }
    const int callbackResult = api.setLocalConnect(agent, [localConnection, serial, agent, &api](int status, std::string devId, std::string message) {
        outputLine("native_connect status=" + std::to_string(status) + " dev=" + devId + " msg=" + message);
        if (!devId.empty() && devId != serial) return;
        if (status == 0) {
            // The local-connect callback is the point at which Bambu Studio
            // installs the device certificate for LAN-only printers.
            api.installDeviceCert(agent, serial, boolEnv("BAMBU_NATIVE_LAN_ONLY", true));
            outputLine("native_install_device_cert dev=" + serial + " stage=local_connect");
        }
        {
            std::lock_guard<std::mutex> lock(localConnection->mutex);
            localConnection->resolved = true;
            localConnection->ok = status == 0;
            localConnection->status = status;
            localConnection->message = std::move(message);
        }
        localConnection->cv.notify_all();
    });
    if (callbackResult != 0) {
        destroyAgent();
        throw std::runtime_error("set_on_local_connect_fn failed: " + std::to_string(callbackResult));
    }
    const int messageCallbackResult = api.setMessage(
        agent,
        [agent, serial, &api](std::string devId, std::string message) {
            if (message == "wait_info" && (devId.empty() || devId == serial)) {
                outputLine("native_message dev=" + devId + " msg=wait_info");
                api.installDeviceCert(agent, serial, boolEnv("BAMBU_NATIVE_LAN_ONLY", true));
                outputLine("native_install_device_cert dev=" + serial + " stage=wait_info");
            }
        });
    if (messageCallbackResult != 0) {
        destroyAgent();
        throw std::runtime_error("set_on_message_fn failed: " + std::to_string(messageCallbackResult));
    }
    const int localMessageCallbackResult = api.setLocalMessage(
        agent,
        [agent, serial, &api](std::string devId, std::string message) {
            // GUI_App::process_network_msg handles this exact signal by
            // installing the device certificate again. The plug-in emits it
            // after the async app-key request, which is the point where its
            // device_pub_key_map becomes usable for project_file.
            if (message == "wait_info" && (devId.empty() || devId == serial)) {
                outputLine("native_local_message dev=" + devId + " msg=wait_info");
                api.installDeviceCert(agent, serial, boolEnv("BAMBU_NATIVE_LAN_ONLY", true));
                outputLine("native_install_device_cert dev=" + serial + " stage=wait_info");
            }
        });
    if (localMessageCallbackResult != 0) {
        destroyAgent();
        throw std::runtime_error("set_on_local_message_fn failed: " + std::to_string(localMessageCallbackResult));
    }
    result = api.updateCert(agent);
    outputLine("native_update_cert result=" + std::to_string(result));
    result = api.connectPrinter(agent, serial, host, "bblp", token, true);
    if (result != 0) { destroyAgent(); throw std::runtime_error("connect_printer failed: " + std::to_string(result)); }

    // Some plug-in builds emit the local-connect callback without emitting the
    // printer-connected callback. Request installation explicitly as well;
    // the operation is idempotent and is required before encrypted printing.
    api.installDeviceCert(agent, serial, boolEnv("BAMBU_NATIVE_LAN_ONLY", true));
    outputLine("native_install_device_cert dev=" + serial);
    result = api.updateCert(agent);
    outputLine("native_update_cert result=" + std::to_string(result) + " stage=connected");

    // connect_printer starts the MQTT loop asynchronously. Calling
    // start_local_print immediately races the CONNACK and makes the plug-in
    // report -4030 (publish MQTT message failed), even though the credentials
    // and the printer are valid. Wait for the local-connect callback before
    // handing the job to the plug-in.
    {
        std::unique_lock<std::mutex> lock(localConnection->mutex);
        const bool resolved = localConnection->cv.wait_for(
            lock,
            std::chrono::seconds(10),
            [&localConnection]() { return localConnection->resolved; });
        if (!resolved) {
            lock.unlock();
            destroyAgent();
            throw std::runtime_error(std::string("local MQTT connection timed out before native ") +
                                     (commandOnly ? "command" : uploadOnly ? "upload" : "print"));
        }
        if (!localConnection->ok) {
            const int status = localConnection->status;
            const std::string message = localConnection->message;
            lock.unlock();
            destroyAgent();
            throw std::runtime_error(
                std::string("local MQTT connection failed before native ") +
                (commandOnly ? "command" : uploadOnly ? "upload" : "print") +
                " status=" + std::to_string(status) +
                (message.empty() ? std::string{} : " message=" + message));
        }
    }

    // GUI_App sends these immediately after a printer connects. They prompt
    // the device to publish its complete state and security metadata before
    // the encrypted project_file message is built.
    requestPrinterState(api, agent, serial);

    // Allow the asynchronous certificate exchange and device-public-key map
    // update to complete before start_local_print publishes project_file.
    if (commandOnly) {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        const int qos = std::clamp(intEnv("BAMBU_NATIVE_COMMAND_QOS", 0), 0, 1);
        const int flag = std::clamp(intEnv("BAMBU_NATIVE_COMMAND_FLAG", 0), 0, 1);
        authorizeDispatch(1);
        result = api.sendMessageToPrinter(agent, serial, commandJson, qos, flag);
        if (result == -4030 || result == -4) {
            // A protected control may be the first command that asks the
            // printer for its public key. A non-zero synchronous return means
            // it was not queued, so one guarded retry cannot duplicate it.
            const int retryWaitMs = std::max(250, intEnv("BAMBU_NATIVE_CONTROL_RETRY_MS", 1000));
            outputLine("native_retry reason=control_cert_bootstrap wait_ms=" + std::to_string(retryWaitMs));
            std::this_thread::sleep_for(std::chrono::milliseconds(retryWaitMs));
            api.installDeviceCert(agent, serial, boolEnv("BAMBU_NATIVE_LAN_ONLY", true));
            const int retryUpdate = api.updateCert(agent);
            outputLine("native_update_cert result=" + std::to_string(retryUpdate) + " stage=control_retry");
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            authorizeDispatch(2);
            result = api.sendMessageToPrinter(agent, serial, commandJson, qos, flag);
        }
        outputLine("native_command result=" + std::to_string(result));
        destroyAgent();
        exitNow(result == 0 ? 0 : 20);
    }

    std::this_thread::sleep_for(std::chrono::seconds(3));

    BBL::PrintParams params = printParamsFromEnv(serial, host, token, file);

    const BBL::OnUpdateStatusFn update = [](int status, int code, std::string message) {
        outputLine("native_update status=" + std::to_string(status) + " code=" +
                   std::to_string(code) + " msg=" + message);
    };
    const BBL::WasCancelledFn cancel = []() { return false; };
    const auto startAuthorizedPrint = [&](int attempt) {
        authorizeDispatch(attempt);
        return api.startLocalPrint(agent, params, update, cancel);
    };
    if (uploadOnly) {
        const std::function<bool(int, std::string)> wait = [](int, std::string) { return false; };
        result = api.startSendGcodeToSdcard(agent, params, update, cancel, wait);
    } else {
        result = startAuthorizedPrint(1);
        if (result == -4030) {
            // The first encrypted publish can be the plug-in's certificate
            // bootstrap. Keep the agent alive long enough for the printer's
            // response to populate device_pub_key_map, then retry exactly once.
            const int retryWaitSeconds = intEnv("BAMBU_NATIVE_CERT_RETRY_SECONDS", 8);
            outputLine("native_retry reason=cert_bootstrap wait_seconds=" + std::to_string(retryWaitSeconds));
            std::this_thread::sleep_for(std::chrono::seconds(std::max(1, retryWaitSeconds)));
            api.installDeviceCert(agent, serial, boolEnv("BAMBU_NATIVE_LAN_ONLY", true));
            const int retryUpdate = api.updateCert(agent);
            outputLine("native_update_cert result=" + std::to_string(retryUpdate) + " stage=retry");
            std::this_thread::sleep_for(std::chrono::seconds(3));
            result = startAuthorizedPrint(2);
        }
    }
    outputLine(std::string(uploadOnly ? "native_upload" : "native_print") + " result=" + std::to_string(result));
    // A one-shot print helper has finished dispatch. Plug-in worker teardown can
    // crash after acceptance; let the OS reclaim it without changing that result.
    // outputLine flushes the receipt before exiting. Upload/control paths retain
    // their existing cleanup, and no dispatched print is replayed here.
    if (!uploadOnly) exitNow(result == 0 ? 0 : 20);
    destroyAgent();
    exitNow(result == 0 ? 0 : 20);
}

struct ServerConnectionState {
    std::mutex mutex;
    std::condition_variable cv;
    bool resolved = false;
    int returnCode = 0;
    int reasonCode = 0;
    // The printer's cloud session: subscribed, and how many reports arrived.
    bool printerConnected = false;
    int printerMessages = 0;
};

// Print the way Bambu Studio's Print button does for a cloud-bound printer
// with no storage for a LAN upload (PrintJob.cpp, SendAttemptRoute::Cloud):
// the plug-in uploads the job to Bambu's cloud with the account Bambu Studio
// is signed in to, and the cloud hands it to the printer. Nothing is sent to
// the printer directly, so no SD card and no LAN certificate are involved.
// probeOnly stops after checking the sign-in and the cloud connection.
void runCloud(NativeApi &api, bool probeOnly) {
    if (!probeOnly && envOr("BAMBU_NATIVE_CONFIRM") != "1") {
        throw std::runtime_error("refusing native print without BAMBU_NATIVE_CONFIRM=1");
    }
    const std::string host = envOr("BAMBU_NATIVE_HOST");
    const std::string token = envOr("BAMBU_NATIVE_ACCESS_CODE");
    const std::string serial = envOr("BAMBU_NATIVE_SERIAL");
    const std::string file = envOr("BAMBU_NATIVE_FILE");
    if (!probeOnly) {
        if (serial.empty() || file.empty()) throw std::runtime_error("native cloud print requires serial and file");
        if (!isRegularFile(file)) throw std::runtime_error("native print file is not readable: " + file);
    }

    const auto setExtraHttpHeader = requiredSymbol<SetExtraHttpHeaderFn>(api.handle, "bambu_network_set_extra_http_header");
    const auto setOnServerConnected = requiredSymbol<SetOnServerConnectedFn>(api.handle, "bambu_network_set_on_server_connected_fn");
    const auto connectServer = requiredSymbol<ConnectServerFn>(api.handle, "bambu_network_connect_server");
    const auto isUserLogin = requiredSymbol<IsUserLoginFn>(api.handle, "bambu_network_is_user_login");
    const auto startPrint = requiredSymbol<StartPrintFn>(api.handle, "bambu_network_start_print");
    const auto setUserSelectedMachine = requiredSymbol<SetUserSelectedMachineFn>(api.handle, "bambu_network_set_user_selected_machine");
    const auto sendMessage = requiredSymbol<SendMessageFn>(api.handle, "bambu_network_send_message");

    const std::string configDir = defaultConfigDir();
    void *agent = api.createAgent(configDir);
    if (!agent) throw std::runtime_error("bambu_network_create_agent returned null");
    const auto fail = [&](const std::string &message) {
        api.destroyAgent(agent);
        throw std::runtime_error(message);
    };

    // Bambu Studio's own start order (GUI_App::on_init_network).
    int result = api.setConfigDir(agent, configDir);
    if (result != 0) fail("set_config_dir failed: " + std::to_string(result));
    result = api.initLog(agent);
    if (result != 0) fail("init_log failed: " + std::to_string(result));
    result = api.setCertFile(agent, defaultCertDir(), envOr("BAMBU_NATIVE_CERT_FILE", "slicer_base64.cer"));
    if (result != 0) fail("set_cert_file failed: " + std::to_string(result));

    // The client identity Bambu Studio gives the plug-in (GUI_App::get_extra_header).
    // The cloud creates print tasks for a known client only.
    std::map<std::string, std::string> headers = {
        {"X-BBL-Client-Type", "slicer"},
        {"X-BBL-Client-Name", envOr("BAMBU_NATIVE_CLIENT_NAME", "BambuStudio")},
        {"X-BBL-Client-Version", envOr("BAMBU_NATIVE_CLIENT_VERSION", "02.09.01.70")},
#if defined(_WIN32)
        {"X-BBL-OS-Type", "windows"},
#elif defined(__APPLE__)
        {"X-BBL-OS-Type", "macos"},
#else
        {"X-BBL-OS-Type", "linux"},
#endif
        {"X-BBL-Language", envOr("BAMBU_NATIVE_CLIENT_LANGUAGE", "en")},
    };
    const std::string osVersion = envOr("BAMBU_NATIVE_OS_VERSION");
    if (!osVersion.empty()) headers["X-BBL-OS-Version"] = osVersion;
    const std::string deviceId = envOr("BAMBU_NATIVE_CLIENT_DEVICE_ID");
    if (!deviceId.empty()) headers["X-BBL-Device-ID"] = deviceId;
    result = setExtraHttpHeader(agent, headers);
    if (result != 0) fail("set_extra_http_header failed: " + std::to_string(result));

    result = api.setQueueOnMain(agent, [](std::function<void()> callback) {
        if (callback) callback();
    });
    if (result != 0) fail("set_queue_on_main_fn failed: " + std::to_string(result));
    auto server = std::make_shared<ServerConnectionState>();
    result = setOnServerConnected(agent, [server](int returnCode, int reasonCode) {
        outputLine("native_server_connect return=" + std::to_string(returnCode) + " reason=" + std::to_string(reasonCode));
        {
            std::lock_guard<std::mutex> lock(server->mutex);
            server->resolved = true;
            server->returnCode = returnCode;
            server->reasonCode = reasonCode;
        }
        server->cv.notify_all();
    });
    if (result != 0) fail("set_on_server_connected_fn failed: " + std::to_string(result));
    // GUI_App's on_printer_connected: once the cloud has subscribed to the
    // printer, ask for its full state and install its certificate. The plug-in
    // learns from those reports whether the printer needs signed commands, and
    // refuses start_print with -3140 until it has.
    result = api.setPrinterConnected(agent, [agent, serial, server, sendMessage, &api](std::string devId) {
        if (serial.empty() || (devId != serial && devId != "tunnel/" + serial)) return;
        outputLine("native_cloud printer=connected");
        const int pushAll = sendMessage(agent, serial,
            R"({"pushing":{"sequence_id":"1","command":"pushall","version":1,"push_target":1}})", 0, 0);
        const int version = sendMessage(agent, serial,
            R"({"info":{"sequence_id":"2","command":"get_version"}})", 1, 0);
        outputLine("native_request command=pushall result=" + std::to_string(pushAll) +
                   " get_version=" + std::to_string(version));
        api.installDeviceCert(agent, serial, false);
        {
            std::lock_guard<std::mutex> lock(server->mutex);
            server->printerConnected = true;
        }
        server->cv.notify_all();
    });
    if (result != 0) fail("set_on_printer_connected_fn failed: " + std::to_string(result));
    result = api.setMessage(agent, [agent, serial, server, &api](std::string devId, std::string message) {
        if (serial.empty() || devId != serial) return;
        // GUI_App::process_network_msg installs the certificate again on this signal.
        if (message == "wait_info") api.installDeviceCert(agent, serial, false);
        {
            std::lock_guard<std::mutex> lock(server->mutex);
            server->printerMessages++;
        }
        server->cv.notify_all();
    });
    if (result != 0) fail("set_on_message_fn failed: " + std::to_string(result));
    result = api.setCountryCode(agent, envOr("BAMBU_NATIVE_COUNTRY", "US"));
    if (result != 0) fail("set_country_code failed: " + std::to_string(result));
    result = api.start(agent);
    if (result != 0) fail("network start failed: " + std::to_string(result));

    // start() restores the session Bambu Studio saved in its settings folder.
    if (!isUserLogin(agent)) {
        fail("no Bambu account is signed in for the cloud route: open Bambu Studio, sign in, and try again");
    }
    outputLine("native_cloud login=1");

    result = connectServer(agent);
    outputLine("native_cloud connect_server result=" + std::to_string(result));
    {
        // Bambu Studio does not wait for this before sending; the print task
        // itself goes over HTTPS. Give the cloud session a moment and report it.
        std::unique_lock<std::mutex> lock(server->mutex);
        const bool resolved = server->cv.wait_for(
            lock, std::chrono::seconds(std::max(1, intEnv("BAMBU_NATIVE_CLOUD_CONNECT_SECONDS", 10))),
            [&server]() { return server->resolved; });
        outputLine(std::string("native_cloud server=") +
                   (!resolved ? "pending" : server->returnCode == 0 ? "connected" : "failed"));
    }
    if (!serial.empty()) {
        // What Bambu Studio does when a cloud printer is selected in its device list.
        result = setUserSelectedMachine(agent, serial);
        outputLine("native_cloud select_machine result=" + std::to_string(result));
        std::unique_lock<std::mutex> lock(server->mutex);
        const auto deadline = std::chrono::steady_clock::now() +
            std::chrono::seconds(std::max(1, intEnv("BAMBU_NATIVE_CLOUD_PRINTER_SECONDS", 20)));
        server->cv.wait_until(lock, deadline, [&server]() { return server->printerConnected && server->printerMessages > 0; });
        outputLine(std::string("native_cloud printer_session=") +
                   (!server->printerConnected ? "pending" : server->printerMessages > 0 ? "reporting" : "silent"));
    }
    if (probeOnly) {
        api.destroyAgent(agent);
        exitNow(0);
    }
    // Let the certificate exchange that follows the first reports settle.
    std::this_thread::sleep_for(std::chrono::seconds(2));

    BBL::PrintParams params = printParamsFromEnv(serial, host, token, file);
    params.connection_type = "cloud";
    // What Bambu Studio records as the reason it did not use the LAN.
    params.comments = envOr("BAMBU_NATIVE_COMMENTS", host.empty() ? "no_ip" : "no_sdcard");

    const BBL::OnUpdateStatusFn update = [](int status, int code, std::string message) {
        outputLine("native_update status=" + std::to_string(status) + " code=" +
                   std::to_string(code) + " msg=" + message);
    };
    const BBL::WasCancelledFn cancel = []() { return false; };
    // The plug-in asks whether the printer has picked the job up. Bambu Studio
    // answers yes after watching its own device state (and on timeout); the
    // server checks the printer's state itself after this helper reports.
    const std::function<bool(int, std::string)> wait = [](int status, std::string) {
        outputLine("native_wait status=" + std::to_string(status));
        return true;
    };

    // Same boundary as the LAN route: the parent approves fresh printer state
    // immediately before each hand-over to the plug-in.
    const int attempts = std::max(1, intEnv("BAMBU_NATIVE_CLOUD_ATTEMPTS", 4));
    for (int attempt = 1; attempt <= attempts; attempt++) {
        outputLine("native_dispatch_request=" + std::to_string(attempt));
        std::string authorization;
        if (!std::getline(std::cin, authorization) ||
            authorization != "native_dispatch_authorized=" + std::to_string(attempt)) {
            fail("native dispatch authorization was missing or rejected");
        }
        result = startPrint(agent, params, update, cancel, wait);
        // -3140: the plug-in has not yet read the printer's signing requirement
        // from its reports. Nothing was sent, so asking again cannot duplicate a job.
        if (result != -3140 || attempt == attempts) break;
        outputLine("native_retry reason=printer_info_not_ready attempt=" + std::to_string(attempt));
        api.installDeviceCert(agent, serial, false);
        std::this_thread::sleep_for(std::chrono::seconds(std::max(1, intEnv("BAMBU_NATIVE_CLOUD_RETRY_SECONDS", 5))));
    }
    outputLine("native_print result=" + std::to_string(result));
    // As for the LAN route: do not let plug-in teardown change an accepted job.
    exitNow(result == 0 ? 0 : 20);
}

} // namespace

// Load the plug-in and resolve every required symbol without any network
// access. On Linux also load the file-tunnel library the plug-in opens from its
// own directory, so missing system libraries surface at setup time.
void runPluginCheck(const NativeApi &api) {
#if defined(_WIN32)
    const std::string plugin = envOr("BAMBU_NATIVE_PLUGIN", defaultPluginPath());
    const std::string source = directoryOf(plugin) + "\\BambuSource.dll";
    const HMODULE tunnel = loadLibraryAt(source);
    if (!tunnel) {
        throw std::runtime_error("could not load Bambu tunnel library: " + source + ": " + lastErrorText());
    }
    FreeLibrary(tunnel);
    outputLine("plugin_version=" + checkedPluginVersion(api));
#elif !defined(__APPLE__)
    (void)api;
    const std::string plugin = envOr("BAMBU_NATIVE_PLUGIN", defaultPluginPath());
    // Resolve beside the plug-in, never through the system library path.
    const std::string::size_type slash = plugin.find_last_of('/');
    const std::string source = (slash == std::string::npos ? std::string("./") : plugin.substr(0, slash + 1)) + "libBambuSource.so";
    void *handle = dlopen(source.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        const char *error = dlerror();
        throw std::runtime_error("could not load Bambu tunnel library: " + source + (error ? std::string(": ") + error : std::string()));
    }
    dlclose(handle);
#else
    (void)api;
#endif
    outputLine("plugin=ok");
}

int main(int argc, char **argv) {
    try {
        const bool pluginCheck = argc == 2 && std::strcmp(argv[1], "--check-plugin") == 0;
        const bool probe = argc == 2 && std::strcmp(argv[1], "--probe") == 0;
        const bool mqttProbe = argc == 2 && std::strcmp(argv[1], "--probe-mqtt") == 0;
        const bool print = argc == 2 && std::strcmp(argv[1], "--print-authorized") == 0;
        const bool cloudPrint = argc == 2 && std::strcmp(argv[1], "--print-cloud-authorized") == 0;
        const bool cloudProbe = argc == 2 && std::strcmp(argv[1], "--probe-cloud") == 0;
        const bool upload = argc == 2 && std::strcmp(argv[1], "--upload") == 0;
        const bool command = argc == 2 && std::strcmp(argv[1], "--command") == 0;
        const bool authorizedCommand = argc == 2 && std::strcmp(argv[1], "--command-authorized") == 0;
        if (!pluginCheck && !probe && !mqttProbe && !print && !cloudPrint && !cloudProbe && !upload && !command && !authorizedCommand) {
            std::cerr << "usage: bambu-native-print --check-plugin|--probe|--probe-mqtt|--probe-cloud|--print-authorized|--print-cloud-authorized|--upload|--command|--command-authorized" << std::endl;
            return 2;
        }
        NativeApi api = loadApi();
#if defined(_WIN32)
        // Refuse an unchecked plug-in build before any agent is created.
        if (!pluginCheck) checkedPluginVersion(api);
#endif
        if (pluginCheck) runPluginCheck(api);
        if (probe) runProbe(api);
        if (mqttProbe) runMqttProbe(api);
        if (print) runOperation(api, NativeOperation::Print);
        if (cloudPrint) runCloud(api, false);
        if (cloudProbe) runCloud(api, true);
        if (upload) runOperation(api, NativeOperation::Upload);
        if (command) runOperation(api, NativeOperation::Command);
        if (authorizedCommand) runOperation(api, NativeOperation::AuthorizedCommand);
        exitNow(0);
    } catch (const std::exception &error) {
        std::cerr << "native_error=" << error.what() << std::endl;
        exitNow(1);
    }
}
