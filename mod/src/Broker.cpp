#include "BoundedLog.h"
#include "IpcProtocol.h"
#include "IpcTransport.h"

#include <windows.h>
#include <commctrl.h>
#include <tlhelp32.h>
#include <mmdeviceapi.h>
#include <functiondiscoverykeys_devpkey.h>
#include <propsys.h>

#include <algorithm>
#include <atomic>
#include <cwctype>
#include <deque>
#include <fstream>
#include <filesystem>
#include <iostream>
#include <iomanip>
#include <memory>
#include <mutex>
#include <new>
#include <sstream>
#include <thread>
#include <vector>

namespace {

constexpr std::uint32_t kDefaultHardwareBufferMs = 20;
constexpr std::uint32_t kMinimumHardwareBufferMs = 1;
constexpr std::uint32_t kMaximumHardwareBufferMs = 100;

std::filesystem::path BrokerIniPath();

std::uint32_t ReadHardwareBufferMs() {
    wchar_t value[32]{};
    GetPrivateProfileStringW(L"mod", L"period_100ns", L"200000", value,
        static_cast<DWORD>(std::size(value)), BrokerIniPath().c_str());
    wchar_t* end{};
    const auto period100ns = wcstoull(value, &end, 10);
    if (end == value || *end != L'\0') return kDefaultHardwareBufferMs;
    const auto milliseconds = (period100ns + 5000u) / 10000u;
    if (milliseconds < kMinimumHardwareBufferMs ||
        milliseconds > kMaximumHardwareBufferMs) {
        return kDefaultHardwareBufferMs;
    }
    return static_cast<std::uint32_t>(milliseconds);
}

bool WriteHardwareBufferMs(std::uint32_t milliseconds) {
    const auto value = std::to_wstring(static_cast<std::uint64_t>(milliseconds) * 10000u);
    const auto path = BrokerIniPath();
    if (!WritePrivateProfileStringW(L"mod", L"period_100ns", value.c_str(), path.c_str())) {
        return false;
    }
    (void)WritePrivateProfileStringW(nullptr, nullptr, nullptr, path.c_str());
    return ReadHardwareBufferMs() == milliseconds;
}

std::wstring ReadSelectedEndpointId() {
    wchar_t value[ammod::ipc::kEndpointIdChars]{};
    GetPrivateProfileStringW(L"mod", L"selected_endpoint_id", L"", value,
        static_cast<DWORD>(std::size(value)), BrokerIniPath().c_str());
    return value;
}

bool WriteSelectedEndpointId(const std::wstring& id) {
    const auto path = BrokerIniPath();
    if (!WritePrivateProfileStringW(L"mod", L"selected_endpoint_id",
                                    id.empty() ? L"" : id.c_str(), path.c_str())) {
        return false;
    }
    (void)WritePrivateProfileStringW(nullptr, nullptr, nullptr, path.c_str());
    return true;
}

bool UseChineseUi() noexcept;

// Enumerate active WASAPI render endpoints into line entries ("id\tFriendlyName").
// The first entry is always the system-default device (id = empty string).
std::vector<std::wstring> BuildEndpointLines() {
    const HRESULT coinit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool uninit = coinit == S_OK || coinit == S_FALSE;

    std::vector<std::wstring> lines;
    const bool chinese = UseChineseUi();
    lines.push_back(std::wstring(L"\t") +
                    (chinese ? L"系统默认设备" : L"System default device"));

    IMMDeviceEnumerator* enumerator{};
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr,
                                   CLSCTX_INPROC_SERVER, __uuidof(IMMDeviceEnumerator),
                                   reinterpret_cast<void**>(&enumerator))) && enumerator) {
        IMMDeviceCollection* collection{};
        if (SUCCEEDED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE,
                                                      &collection)) && collection) {
            UINT count{};
            collection->GetCount(&count);
            for (UINT index = 0; index < count; ++index) {
                IMMDevice* device{};
                if (FAILED(collection->Item(index, &device)) || !device) continue;

                LPWSTR deviceId{};
                if (FAILED(device->GetId(&deviceId)) || !deviceId) {
                    device->Release();
                    continue;
                }
                const std::wstring id(deviceId);
                CoTaskMemFree(deviceId);

                std::wstring name;
                IPropertyStore* props{};
                if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, &props)) && props) {
                    PROPVARIANT var;
                    PropVariantInit(&var);
                    if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &var)) &&
                        var.vt == VT_LPWSTR && var.pwszVal) {
                        name = var.pwszVal;
                    }
                    PropVariantClear(&var);
                    props->Release();
                }
                if (name.empty()) name = id;

                lines.push_back(id + L'\t' + name);
                device->Release();
            }
            collection->Release();
        }
        enumerator->Release();
    }

    if (uninit) CoUninitialize();
    return lines;
}

using namespace ammod::ipc;

std::atomic<std::uint64_t> g_endpointListGeneration{1};

std::vector<Message> BuildEndpointListMessages() {
    const auto lines = BuildEndpointLines();
    constexpr std::size_t kMaxPayloadChars = kEndpointListChars - 1u;
    std::vector<std::wstring> payloads;
    std::wstring current;
    for (const auto& line : lines) {
        if (line.size() > kMaxPayloadChars) continue;
        const std::size_t extra = current.empty() ? line.size() : (1u + line.size());
        if (!current.empty() && current.size() + extra > kMaxPayloadChars) {
            payloads.push_back(std::move(current));
            current.clear();
        }
        if (!current.empty()) current += L'\n';
        current += line;
    }
    if (!current.empty()) payloads.push_back(std::move(current));
    if (payloads.empty()) payloads.emplace_back();
    if (payloads.size() > 255u) payloads.resize(255u);

    const auto listGeneration = g_endpointListGeneration.fetch_add(1, std::memory_order_acq_rel);
    const auto totalChunks = static_cast<std::uint8_t>(payloads.size());
    std::vector<Message> messages;
    messages.reserve(payloads.size());
    for (std::size_t i = 0; i < payloads.size(); ++i) {
        auto msg = NewMessage(MessageType::EndpointList, Role::Broker);
        msg.senderPid = GetCurrentProcessId();
        GetSystemTimeAsFileTime(&msg.timestampUtc);
        msg.generation = listGeneration;
        msg.chunkIndex = static_cast<std::uint8_t>(i);
        msg.chunkCount = totalChunks;
        wcsncpy_s(msg.detail, payloads[i].c_str(), _TRUNCATE);
        messages.push_back(msg);
    }
    return messages;
}

struct Client {
    HANDLE pipe{};
    Role role{Role::Unknown};
    DWORD pid{};
    HANDLE wakeEvent{};
    std::mutex sendMutex;
    std::deque<Message> outbound;

    Client(HANDLE p, Role r, DWORD id) : pipe(p), role(r), pid(id) {
        wakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    ~Client() {
        if (wakeEvent) CloseHandle(wakeEvent);
    }
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    void Enqueue(const Message& message) {
        {
            std::lock_guard lock(sendMutex);
            constexpr std::size_t kMaxOutbound = 256;
            if (outbound.size() >= kMaxOutbound) {
                outbound.pop_front();
            }
            outbound.push_back(message);
        }
        if (wakeEvent) SetEvent(wakeEvent);
    }

    bool PopOutbound(Message& out) {
        std::lock_guard lock(sendMutex);
        if (outbound.empty()) return false;
        out = outbound.front();
        outbound.pop_front();
        return true;
    }
};

std::mutex g_mutex;
std::mutex g_logMutex;
std::atomic<bool> g_shutdown{};
HANDLE g_shutdownEvent{};
HANDLE g_endpointRefreshEvent{};
std::atomic<std::uint64_t> g_lastErrorDialogSignature{};
std::vector<std::shared_ptr<Client>> g_clients;
Message g_status = [] {
    auto message = NewMessage(MessageType::StatusChanged, Role::Broker);
    message.state = RuntimeState::Off;
    return message;
}();

void Log(const std::wstring& text);
void Broadcast(const Message& message, HANDLE source);
void BroadcastToRole(const Message& message, Role role);
std::vector<DWORD> FindProcesses(const wchar_t* executableName);

void RequestShutdown() noexcept {
    g_shutdown.store(true, std::memory_order_release);
    if (g_shutdownEvent) SetEvent(g_shutdownEvent);
}

class EndpointNotificationClient final : public IMMNotificationClient {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override {
        if (!object) return E_POINTER;
        *object = nullptr;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IMMNotificationClient)) {
            *object = static_cast<IMMNotificationClient*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG remaining = --references_;
        if (!remaining) delete this;
        return remaining;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override {
        SignalRefresh();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override {
        SignalRefresh();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override {
        SignalRefresh();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override {
        if (flow == eRender && (role == eConsole || role == eMultimedia)) {
            SignalRefresh();
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY key) override {
        if (key.fmtid == PKEY_Device_FriendlyName.fmtid && key.pid == PKEY_Device_FriendlyName.pid) {
            SignalRefresh();
        }
        return S_OK;
    }

private:
    ~EndpointNotificationClient() = default;
    static void SignalRefresh() noexcept {
        if (g_endpointRefreshEvent) SetEvent(g_endpointRefreshEvent);
    }
    std::atomic<ULONG> references_{1};
};

DWORD WINAPI EndpointWatcherThread(void*) {
    const HRESULT coinit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool uninit = coinit == S_OK || coinit == S_FALSE;

    IMMDeviceEnumerator* enumerator{};
    EndpointNotificationClient* notifyClient{};
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr,
                                   CLSCTX_INPROC_SERVER, __uuidof(IMMDeviceEnumerator),
                                   reinterpret_cast<void**>(&enumerator))) && enumerator) {
        notifyClient = new (std::nothrow) EndpointNotificationClient();
        if (notifyClient) {
            if (FAILED(enumerator->RegisterEndpointNotificationCallback(notifyClient))) {
                notifyClient->Release();
                notifyClient = nullptr;
            }
        }
    }

    HANDLE handles[2] = {g_shutdownEvent, g_endpointRefreshEvent};
    while (!g_shutdown.load(std::memory_order_acquire)) {
        const DWORD wait = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
        if (wait == WAIT_OBJECT_0 || wait == WAIT_FAILED) break;
        if (wait == WAIT_OBJECT_0 + 1) {
            // Coalesce bursty PnP notifications (e.g. USB DAC arrival/removal).
            while (!g_shutdown.load(std::memory_order_acquire)) {
                const DWORD coalesce = WaitForMultipleObjects(2, handles, FALSE, 150);
                if (coalesce == WAIT_OBJECT_0) break;
                if (coalesce == WAIT_TIMEOUT) break;
            }
            if (g_shutdown.load(std::memory_order_acquire)) break;
            const auto messages = BuildEndpointListMessages();
            Log(L"endpoint topology changed; broadcasting chunks=" +
                std::to_wstring(messages.size()));
            for (const auto& msg : messages) {
                BroadcastToRole(msg, Role::Ui);
                BroadcastToRole(msg, Role::Controller);
            }
        }
    }

    if (enumerator && notifyClient) {
        enumerator->UnregisterEndpointNotificationCallback(notifyClient);
    }
    if (notifyClient) notifyClient->Release();
    if (enumerator) enumerator->Release();
    if (uninit) CoUninitialize();
    return 0;
}

bool UseChineseUi() noexcept {
    const LANGID language = GetUserDefaultUILanguage();
    return PRIMARYLANGID(language) == LANG_CHINESE;
}

HWND FindAppleMusicWindow() noexcept {
    struct Search final {
        DWORD pid{};
        HWND window{};
    } search;
    const auto processes = FindProcesses(L"AppleMusic.exe");
    if (processes.empty()) return nullptr;
    search.pid = processes.front();
    EnumWindows(+[](HWND window, LPARAM context) -> BOOL {
        auto* search = reinterpret_cast<Search*>(context);
        DWORD pid{};
        GetWindowThreadProcessId(window, &pid);
        if (pid != search->pid || !IsWindowVisible(window) || GetWindow(window, GW_OWNER)) {
            return TRUE;
        }
        search->window = window;
        return FALSE;
    }, reinterpret_cast<LPARAM>(&search));
    return search.window;
}

HRESULT CALLBACK ErrorDialogCallback(HWND dialog, UINT notification,
                                     WPARAM, LPARAM, LONG_PTR callbackData) {
    if (notification == TDN_CREATED && dialog) {
        const HWND owner = reinterpret_cast<HWND>(callbackData);
        RECT dialogRect{};
        RECT anchorRect{};
        const bool haveDialog = GetWindowRect(dialog, &dialogRect) != FALSE;
        bool haveAnchor = owner && IsWindow(owner) && GetWindowRect(owner, &anchorRect) != FALSE;
        const HMONITOR monitor = MonitorFromWindow(
            haveAnchor ? owner : dialog, MONITOR_DEFAULTTONEAREST);
        MONITORINFO monitorInfo{sizeof(monitorInfo)};
        const bool haveMonitor = monitor && GetMonitorInfoW(monitor, &monitorInfo) != FALSE;
        if (!haveAnchor && haveMonitor) {
            anchorRect = monitorInfo.rcWork;
            haveAnchor = true;
        }
        LONG x = 0;
        LONG y = 0;
        if (haveDialog && haveAnchor) {
            const LONG width = dialogRect.right - dialogRect.left;
            const LONG height = dialogRect.bottom - dialogRect.top;
            x = anchorRect.left + ((anchorRect.right - anchorRect.left) - width) / 2;
            y = anchorRect.top + ((anchorRect.bottom - anchorRect.top) - height) / 2;
            if (haveMonitor) {
                x = std::clamp(x, monitorInfo.rcWork.left,
                               std::max(monitorInfo.rcWork.left, monitorInfo.rcWork.right - width));
                y = std::clamp(y, monitorInfo.rcWork.top,
                               std::max(monitorInfo.rcWork.top, monitorInfo.rcWork.bottom - height));
            }
        }
        SetWindowPos(dialog, HWND_TOPMOST, x, y, 0, 0,
                     SWP_NOSIZE | SWP_SHOWWINDOW);
        SetForegroundWindow(dialog);
    }
    return S_OK;
}

bool ClearPlayerLoad() {
    wchar_t modulePath[32768]{};
    const DWORD chars = GetModuleFileNameW(
        nullptr, modulePath, static_cast<DWORD>(std::size(modulePath)));
    if (!chars || chars >= std::size(modulePath)) return false;
    const auto helper = std::filesystem::path(modulePath).parent_path() /
        L"am_exclusive_media_control.exe";
    if (GetFileAttributesW(helper.c_str()) == INVALID_FILE_ATTRIBUTES) return false;
    std::wstring command = L"\"" + helper.wstring() + L"\" reject-current";
    std::vector<wchar_t> mutableCommand(command.begin(), command.end());
    mutableCommand.push_back(L'\0');
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(helper.c_str(), mutableCommand.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, helper.parent_path().c_str(),
                        &startup, &process)) {
        return false;
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return true;
}

void ShowErrorDialogAsync(ErrorCategory error, HRESULT result,
                          std::uint64_t generation) {
    if (error == ErrorCategory::None) error = ErrorCategory::Internal;
    const auto signature = (generation << 16u) ^ static_cast<std::uint64_t>(error);
    if (signature != 0 && g_lastErrorDialogSignature.exchange(signature) == signature) {
        return;
    }
    std::thread([error, result] {
        // Let a normal Apple Music shutdown remove its window before deciding
        // whether a disconnected Agent represents a user-visible failure.
        Sleep(250);
        const auto previousDpi = SetThreadDpiAwarenessContext(
            DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        const bool chinese = UseChineseUi();
        const HWND owner = FindAppleMusicWindow();
        if (!owner) {
            Log(L"error dialog suppressed because Apple Music has no visible window error=" +
                std::to_wstring(static_cast<unsigned>(error)));
            if (previousDpi) SetThreadDpiAwarenessContext(previousDpi);
            return;
        }
        const bool loadClearLaunched = ClearPlayerLoad();
        Log(L"error cleanup clear-player-load launched=" +
            std::to_wstring(loadClearLaunched));
        const wchar_t* reason{};
        switch (error) {
        case ErrorCategory::UnsupportedLocalInt32:
            reason = chinese ? L"不支持本地 32 位整数音频。"
                             : L"Local 32-bit integer audio is not supported.";
            break;
        case ErrorCategory::BitPerfectFormatUnavailable:
            reason = chinese ? L"DAC 不支持当前音源格式。"
                             : L"The DAC does not support the current source format.";
            break;
        case ErrorCategory::FormatUnsupported:
            reason = chinese ? L"声卡驱动拒绝了当前独占格式。"
                             : L"The audio driver rejected the current exclusive format.";
            break;
        case ErrorCategory::ExclusiveNotAllowed:
            reason = chinese ? L"当前播放设备未允许应用使用独占模式。"
                             : L"Exclusive mode is disabled for the current playback device.";
            break;
        case ErrorCategory::DeviceInUse:
            reason = chinese ? L"当前播放设备正被其他程序独占。"
                             : L"The current playback device is in exclusive use by another app.";
            break;
        case ErrorCategory::DeviceChanged:
        case ErrorCategory::DeviceInvalidated:
            reason = chinese ? L"播放设备已变化或不可用。"
                             : L"The playback device changed or is unavailable.";
            break;
        case ErrorCategory::EndpointUnavailable:
            reason = chinese ? L"当前默认播放设备不可用。"
                             : L"The current default playback device is unavailable.";
            break;
        case ErrorCategory::AudioServiceUnavailable:
            reason = chinese ? L"Windows 音频服务当前不可用。"
                             : L"The Windows Audio service is currently unavailable.";
            break;
        case ErrorCategory::BufferSizeNotAligned:
            reason = chinese ? L"声卡驱动不支持当前硬件缓冲区。"
                             : L"The audio driver does not support the current hardware buffer.";
            break;
        case ErrorCategory::Timeout:
            reason = chinese ? L"独占设备已启动，但 Apple Music 未继续提交音频。"
                             : L"The exclusive device started, but Apple Music stopped submitting audio.";
            break;
        case ErrorCategory::HookLoadFailed:
        case ErrorCategory::PipeUnavailable:
        case ErrorCategory::BrokerUnavailable:
        case ErrorCategory::AgentNotFound:
        case ErrorCategory::AgentExited:
        case ErrorCategory::AgentNotOwner:
            reason = chinese ? L"独占音频组件意外断开或未能启动。"
                             : L"The exclusive audio component disconnected or could not start.";
            break;
        case ErrorCategory::AccessDenied:
            reason = chinese ? L"Windows 拒绝了独占音频组件所需的访问权限。"
                             : L"Windows denied access required by the exclusive audio component.";
            break;
        default:
            reason = chinese ? L"初始化或输出独占音频时发生错误。"
                             : L"An error occurred while initializing or rendering exclusive audio.";
            break;
        }
        std::wstring text = reason;
        if (FAILED(result)) {
            std::wostringstream code;
            code << L"\n\n" << (chinese ? L"错误代码：0x" : L"Error code: 0x")
                 << std::uppercase << std::hex << std::setw(8) << std::setfill(L'0')
                 << static_cast<std::uint32_t>(result);
            text += code.str();
        }
        text += loadClearLaunched
            ? (chinese ? L"\n\n已清空当前播放；独占模式保持开启。"
                       : L"\n\nThe current load was cleared; Exclusive mode remains enabled.")
            : (chinese ? L"\n\n无法清空当前播放；独占模式仍保持开启。"
                       : L"\n\nThe current load could not be cleared; Exclusive mode remains enabled.");
        const wchar_t* title = L"AMExclusive";
        const wchar_t* mainInstruction =
            (error == ErrorCategory::UnsupportedLocalInt32 ||
             error == ErrorCategory::BitPerfectFormatUnavailable)
            ? (chinese ? L"无法播放" : L"Unable to play")
            : (chinese ? L"独占输出失败" : L"Exclusive output failed");
        const wchar_t* button = chinese ? L"确定" : L"OK";
        TASKDIALOG_BUTTON buttons[]{{IDOK, button}};
        TASKDIALOGCONFIG dialog{};
        dialog.cbSize = sizeof(dialog);
        // Do not pass AppleMusic.exe's cross-process HWND as hwndParent, which
        // attaches Win32 input queues across processes. Pass it only in
        // lpCallbackData so ErrorDialogCallback can center over Apple Music.
        dialog.hwndParent = nullptr;
        dialog.dwFlags = TDF_SIZE_TO_CONTENT;
        dialog.pszWindowTitle = L"AMExclusive";
        dialog.pszMainIcon = TD_ERROR_ICON;
        dialog.pszMainInstruction = mainInstruction;
        dialog.pszContent = text.c_str();
        dialog.cButtons = static_cast<UINT>(std::size(buttons));
        dialog.pButtons = buttons;
        dialog.nDefaultButton = IDOK;
        dialog.pfCallback = ErrorDialogCallback;
        dialog.lpCallbackData = reinterpret_cast<LONG_PTR>(owner);
        Log(L"error dialog show error=" +
            std::to_wstring(static_cast<unsigned>(error)) +
            L" anchor=" + std::to_wstring(reinterpret_cast<std::uintptr_t>(owner)));
        int pressed{};
        const HRESULT hr = TaskDialogIndirect(&dialog, &pressed, nullptr, nullptr);
        Log(L"error dialog closed hr=" + std::to_wstring(hr) +
            L" button=" + std::to_wstring(pressed));
        if (FAILED(hr)) {
            // Extremely old/unusual Common Controls configurations may not
            // expose TaskDialog. Keep a final fallback rather than losing a
            // user-visible exclusive-output error entirely.
            MessageBoxW(nullptr, text.c_str(), title,
                        MB_OK | MB_ICONERROR | MB_TOPMOST | MB_SETFOREGROUND);
        }
        if (previousDpi) SetThreadDpiAwarenessContext(previousDpi);
    }).detach();
}

std::vector<DWORD> FindProcesses(const wchar_t* executableName) {
    std::vector<DWORD> result;
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return result;
    PROCESSENTRY32W entry{sizeof(entry)};
    if (Process32FirstW(snapshot, &entry)) {
        do {
            DWORD targetSession{}, ownSession{};
            if (_wcsicmp(entry.szExeFile, executableName) == 0 &&
                ProcessIdToSessionId(entry.th32ProcessID, &targetSession) &&
                ProcessIdToSessionId(GetCurrentProcessId(), &ownSession) &&
                targetSession == ownSession) result.push_back(entry.th32ProcessID);
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return result;
}

bool IsModuleLoaded(DWORD pid, const wchar_t* moduleName) {
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    if (snapshot == INVALID_HANDLE_VALUE) return false;
    MODULEENTRY32W entry{sizeof(entry)};
    bool found = false;
    if (Module32FirstW(snapshot, &entry)) {
        do {
            if (_wcsicmp(entry.szModule, moduleName) == 0) {
                found = true;
                break;
            }
        } while (Module32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return found;
}

std::filesystem::path ProcessImagePath(DWORD pid) {
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return {};
    std::wstring path(32768, L'\0');
    DWORD chars = static_cast<DWORD>(path.size());
    const bool queried = QueryFullProcessImageNameW(process, 0, path.data(), &chars) != FALSE;
    CloseHandle(process);
    if (!queried) return {};
    path.resize(chars);
    return path;
}

bool IsVerifiedAppleMusicDir(const std::filesystem::path& imagePath,
                             const wchar_t* expectedExe) {
    if (imagePath.empty()) return false;
    if (_wcsicmp(imagePath.filename().c_str(), expectedExe) != 0) return false;
    const auto dir = imagePath.parent_path();
    std::error_code ec;
    // Verify the executable resides alongside Apple Music's paired binaries
    // rather than an unrelated process with a spoofed filename.
    return std::filesystem::exists(dir / L"AppleMusic.exe", ec) &&
           std::filesystem::exists(dir / L"AMPLibraryAgent.exe", ec);
}

bool IsAppleMusicProcess(DWORD pid) {
    return IsVerifiedAppleMusicDir(ProcessImagePath(pid), L"AppleMusic.exe");
}

bool IsAppleMusicAgentProcess(DWORD pid) {
    return IsVerifiedAppleMusicDir(ProcessImagePath(pid), L"AMPLibraryAgent.exe");
}

std::filesystem::path BrokerIniPath() {
    wchar_t path[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
    if (!length || length >= std::size(path)) return L"am-exclusive.ini";
    return std::filesystem::path(path).parent_path() / L"am-exclusive.ini";
}

bool InjectModule(DWORD pid, const std::filesystem::path& dllPath) {
    const DWORD access = PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION |
                         PROCESS_VM_WRITE | PROCESS_VM_READ;
    HANDLE process = OpenProcess(access, FALSE, pid);
    if (!process) return false;
    const std::wstring dll = dllPath.wstring();
    const SIZE_T bytes = (dll.size() + 1) * sizeof(wchar_t);
    void* remote = VirtualAllocEx(process, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remote || !WriteProcessMemory(process, remote, dll.c_str(), bytes, nullptr)) {
        if (remote) VirtualFreeEx(process, remote, 0, MEM_RELEASE);
        CloseHandle(process);
        return false;
    }
    const auto loadLibrary = reinterpret_cast<LPTHREAD_START_ROUTINE>(
        GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW"));
    HANDLE thread = CreateRemoteThread(process, nullptr, 0, loadLibrary, remote, 0, nullptr);
    if (!thread) {
        VirtualFreeEx(process, remote, 0, MEM_RELEASE);
        CloseHandle(process);
        return false;
    }
    const DWORD wait = WaitForSingleObject(thread, 30000);
    DWORD module{};
    if (wait == WAIT_OBJECT_0) GetExitCodeThread(thread, &module);
    CloseHandle(thread);
    if (wait == WAIT_OBJECT_0) VirtualFreeEx(process, remote, 0, MEM_RELEASE);
    CloseHandle(process);
    return wait == WAIT_OBJECT_0 && module != 0;
}

DWORD WINAPI ProcessWatcher(void*) {
    wchar_t brokerPath[MAX_PATH]{};
    GetModuleFileNameW(nullptr, brokerPath, static_cast<DWORD>(std::size(brokerPath)));
    const auto directory = std::filesystem::path(brokerPath).parent_path();
    const auto uiDll = directory / L"am-exclusive-ui.dll";
    const auto hookDll = directory / L"am-exclusive-hook.dll";
    DWORD boundHostPid{};
    HANDLE boundHostProcess{};
    const ULONGLONG bindDeadline = GetTickCount64() + 3000ULL;
    while (!g_shutdown.load()) {
        if (boundHostProcess) {
            const DWORD hostState = WaitForSingleObject(boundHostProcess, 0);
            if (hostState == WAIT_OBJECT_0) {
                Log(L"companion exit: bound AppleMusic host terminated pid=" +
                    std::to_wstring(boundHostPid));
                RequestShutdown();
                break;
            }
            if (hostState == WAIT_FAILED) {
                Log(L"companion exit: bound AppleMusic host wait failed pid=" +
                    std::to_wstring(boundHostPid));
                RequestShutdown();
                break;
            }
        }

        bool uiPresent = false;
        if (!boundHostProcess) {
            const auto uiProcesses = FindProcesses(L"AppleMusic.exe");
            for (DWORD pid : uiProcesses) {
                if (!IsAppleMusicProcess(pid)) {
                    Log(L"watcher could not resolve AppleMusic PID=" + std::to_wstring(pid));
                    continue;
                }
                HANDLE host = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
                                          FALSE, pid);
                if (!host) {
                    Log(L"watcher could not bind AppleMusic PID=" + std::to_wstring(pid));
                    continue;
                }
                boundHostPid = pid;
                boundHostProcess = host;
                uiPresent = true;
                Log(L"companion bound to AppleMusic host pid=" + std::to_wstring(pid));
                break;
            }
            if (!boundHostProcess && GetTickCount64() >= bindDeadline) {
                Log(L"companion exit: no AppleMusic host appeared within startup grace");
                RequestShutdown();
                break;
            }
        } else {
            uiPresent = true;
        }

        if (uiPresent &&
            !IsModuleLoaded(boundHostPid, L"am-exclusive-ui.dll") &&
            std::filesystem::exists(uiDll)) {
            const bool ok = InjectModule(boundHostPid, uiDll);
            Log(L"watcher UI injection pid=" + std::to_wstring(boundHostPid) +
                L" ok=" + std::to_wstring(ok));
        }

        bool agentPresent = false;
        bool agentHookReady = false;
        const auto agentProcesses = FindProcesses(L"AMPLibraryAgent.exe");
        const bool anyAgentPresent = !agentProcesses.empty();
        for (DWORD pid : agentProcesses) {
            if (!IsAppleMusicAgentProcess(pid)) {
                Log(L"watcher could not resolve AMPLibraryAgent PID=" + std::to_wstring(pid));
                continue;
            }
            agentPresent = true;
            agentHookReady = IsModuleLoaded(pid, L"am-exclusive-hook.dll");
            if (boundHostProcess && !agentHookReady && std::filesystem::exists(hookDll)) {
                const bool ok = InjectModule(pid, hookDll);
                if (ok) agentHookReady = true;
                Log(L"watcher Agent injection pid=" + std::to_wstring(pid) +
                    L" ok=" + std::to_wstring(ok));
            }
        }

        // The companion is a strict child of one AppleMusic.exe lifetime. Before
        // binding, poll briefly for the AppModel-started host. After binding, wait
        // on that exact process handle instead of treating AMPLibraryAgent as an
        // alternate host. This means an Agent that lingers cannot keep the
        // companion alive, and a later AppleMusic process gets a fresh companion.
        DWORD watcherDelayMs = 500;
        if (!boundHostProcess) watcherDelayMs = 25;
        else if (!anyAgentPresent) watcherDelayMs = 25;
        else if (anyAgentPresent && !agentHookReady) watcherDelayMs = 100;
        else if (agentPresent) watcherDelayMs = 500;

        if (boundHostProcess) {
            const DWORD wait = WaitForSingleObject(boundHostProcess, watcherDelayMs);
            if (wait == WAIT_OBJECT_0) {
                Log(L"companion exit: bound AppleMusic host terminated pid=" +
                    std::to_wstring(boundHostPid));
                RequestShutdown();
                break;
            }
            if (wait == WAIT_FAILED) {
                Log(L"companion exit: bound AppleMusic host wait failed pid=" +
                    std::to_wstring(boundHostPid));
                RequestShutdown();
                break;
            }
        } else {
            Sleep(watcherDelayMs);
        }
    }
    if (boundHostProcess) CloseHandle(boundHostProcess);
    return 0;
}

void Log(const std::wstring& text) {
    SYSTEMTIME now{};
    GetLocalTime(&now);
    std::wostringstream line;
    line << std::setfill(L'0') << std::setw(4) << now.wYear << L'-' << std::setw(2) << now.wMonth
         << L'-' << std::setw(2) << now.wDay << L'T' << std::setw(2) << now.wHour << L':'
         << std::setw(2) << now.wMinute << L':' << std::setw(2) << now.wSecond << L'.'
         << std::setw(3) << now.wMilliseconds << L" uptimeMs=" << GetTickCount64()
         << L" pid=" << GetCurrentProcessId() << L" tid=" << GetCurrentThreadId() << L" " << text;
    const auto logPath = BrokerIniPath().parent_path() / L"am-exclusive-broker.log";
    ammod::logging::AppendWideLine(logPath, g_logMutex, line.str(), 4ull * 1024ull * 1024ull, 2);
}

void RemoveClient(HANDLE pipe) {
    Message status{};
    bool publishStatus = false;
    bool showError = false;
    {
        std::lock_guard lock(g_mutex);
        Role removedRole = Role::Unknown;
        for (const auto& client : g_clients) {
            if (client->pipe == pipe) {
                removedRole = client->role;
                break;
            }
        }
        std::erase_if(g_clients, [pipe](const std::shared_ptr<Client>& client) {
            return client->pipe == pipe;
        });
        if (removedRole == Role::Agent) {
            const bool anyAgent = std::any_of(g_clients.begin(), g_clients.end(),
                [](const std::shared_ptr<Client>& client) { return client->role == Role::Agent; });
            if (!anyAgent) {
                const bool failedWhileRunning = g_status.enabledIntent &&
                    (g_status.state == RuntimeState::Requested ||
                     g_status.state == RuntimeState::Probing ||
                     g_status.state == RuntimeState::Initializing ||
                     g_status.state == RuntimeState::AlignRetry ||
                     g_status.state == RuntimeState::Active);
                ++g_status.generation;
                g_status.state = g_status.enabledIntent
                    ? RuntimeState::WaitingForStream : RuntimeState::Off;
                g_status.error = failedWhileRunning
                    ? ErrorCategory::PipeUnavailable : ErrorCategory::None;
                g_status.hresult = failedWhileRunning
                    ? HRESULT_FROM_WIN32(ERROR_BROKEN_PIPE) : S_OK;
                g_status.senderPid = GetCurrentProcessId();
                GetSystemTimeAsFileTime(&g_status.timestampUtc);
                status = g_status;
                publishStatus = true;
                showError = failedWhileRunning;
            }
        }
    }
    if (publishStatus) Broadcast(status, nullptr);
    if (showError) ShowErrorDialogAsync(status.error, status.hresult, status.generation);
}

void Broadcast(const Message& message, HANDLE source = nullptr) {
    std::vector<std::shared_ptr<Client>> targets;
    {
        std::lock_guard lock(g_mutex);
        targets.reserve(g_clients.size());
        if (source) {
            for (const auto& client : g_clients) {
                if (client->pipe == source) targets.push_back(client);
            }
        }
        for (const auto& client : g_clients) {
            if (client->pipe != source) targets.push_back(client);
        }
    }
    for (const auto& client : targets) {
        client->Enqueue(message);
    }
}

void BroadcastToRole(const Message& message, Role role) {
    std::vector<std::shared_ptr<Client>> targets;
    {
        std::lock_guard lock(g_mutex);
        for (const auto& client : g_clients) {
            if (client->role == role) targets.push_back(client);
        }
    }
    for (const auto& client : targets) {
        client->Enqueue(message);
    }
}

void PublishStatus(HANDLE source) {
    Message status{};
    {
        std::lock_guard lock(g_mutex);
        g_status.senderPid = GetCurrentProcessId();
        GetSystemTimeAsFileTime(&g_status.timestampUtc);
        status = g_status;
    }
    Broadcast(status, source);
}

void HandleMessage(const Message& incoming, HANDLE source) {
    Log(L"handle type=" + std::to_wstring(static_cast<unsigned>(incoming.type)) +
        L" role=" + std::to_wstring(static_cast<unsigned>(incoming.role)));
    if (incoming.type == MessageType::TransportIntent &&
        (incoming.role == Role::Ui || incoming.role == Role::Controller)) {
        BroadcastToRole(incoming, Role::Agent);
        return;
    }
    Message status{};
    bool showError = false;
    {
        std::lock_guard lock(g_mutex);
        if (incoming.type == MessageType::SetEnabled) {
            const bool newIntent = incoming.enabledIntent != 0;
            g_status.generation++;
            g_status.enabledIntent = newIntent ? 1 : 0;
            if (newIntent) {
                g_status.state = RuntimeState::Requested;
            } else {
                const bool liveExclusive = g_status.state == RuntimeState::Active ||
                                           g_status.state == RuntimeState::Initializing ||
                                           g_status.state == RuntimeState::AlignRetry;
                g_status.state = liveExclusive ? RuntimeState::DisablePending : RuntimeState::Off;
            }
            g_status.error = ErrorCategory::None;
            g_status.hresult = S_OK;
        } else if (incoming.type == MessageType::SetHardwareBuffer &&
                   (incoming.role == Role::Ui || incoming.role == Role::Controller)) {
            if (incoming.hardwareBufferMs >= kMinimumHardwareBufferMs &&
                incoming.hardwareBufferMs <= kMaximumHardwareBufferMs) {
                if (WriteHardwareBufferMs(incoming.hardwareBufferMs)) {
                    g_status.generation++;
                    g_status.hardwareBufferMs = incoming.hardwareBufferMs;
                    g_status.error = ErrorCategory::None;
                    g_status.hresult = S_OK;
                    Log(L"hardware buffer persisted milliseconds=" +
                        std::to_wstring(g_status.hardwareBufferMs));
                } else {
                    Log(L"hardware buffer persistence failed milliseconds=" +
                        std::to_wstring(incoming.hardwareBufferMs) + L" error=" +
                        std::to_wstring(GetLastError()));
                }
            }
        } else if (incoming.type == MessageType::SetEndpoint &&
                   (incoming.role == Role::Ui || incoming.role == Role::Controller)) {
            // Persist the chosen endpoint GUID (may be empty = system default)
            const std::wstring newId(incoming.selectedEndpointId);
            if (WriteSelectedEndpointId(newId)) {
                g_status.generation++;
                wcsncpy_s(g_status.selectedEndpointId, newId.c_str(), _TRUNCATE);
                g_status.error = ErrorCategory::None;
                g_status.hresult = S_OK;
                Log(L"selected endpoint persisted id=" + newId);
            } else {
                Log(L"selected endpoint persistence failed id=" + newId +
                    L" error=" + std::to_wstring(GetLastError()));
            }
        } else if (incoming.type == MessageType::StatusChanged) {
            const auto generation = std::max(g_status.generation + 1, incoming.generation);
            const auto persistedIntent = g_status.enabledIntent;
            const auto persistedHardwareBufferMs = g_status.hardwareBufferMs;
            // Preserve the broker-owned selected endpoint across Agent events.
            wchar_t persistedEndpointId[ammod::ipc::kEndpointIdChars];
            wcsncpy_s(persistedEndpointId, g_status.selectedEndpointId, _TRUNCATE);
            g_status = incoming;
            g_status.type = MessageType::StatusChanged;
            g_status.role = Role::Broker;
            g_status.generation = generation;
            // Agent lifecycle/status events describe the current processing
            // phase; they do not represent a user toggle. Preserve the
            // broker-owned intent so an Agent event cannot erase the user's
            // persisted exclusive request.
            if (incoming.role == Role::Agent) {
                g_status.enabledIntent = persistedIntent;
                g_status.hardwareBufferMs = persistedHardwareBufferMs;
                wcsncpy_s(g_status.selectedEndpointId, persistedEndpointId, _TRUNCATE);
                if (persistedIntent && incoming.state == RuntimeState::Off) {
                    g_status.state = RuntimeState::WaitingForStream;
                }
            }
            if (g_status.state != RuntimeState::Active) {
                g_status.format[0] = L'\0';
            }
        } else if (incoming.type == MessageType::AttemptFailed) {
            const auto generation = std::max(g_status.generation + 1, incoming.generation);
            const auto persistedIntent = g_status.enabledIntent;
            const auto persistedHardwareBufferMs = g_status.hardwareBufferMs;
            wchar_t persistedEndpointId[ammod::ipc::kEndpointIdChars];
            wcsncpy_s(persistedEndpointId, g_status.selectedEndpointId, _TRUNCATE);
            g_status = incoming;
            g_status.type = MessageType::StatusChanged;
            g_status.role = Role::Broker;
            g_status.generation = generation;
            g_status.hardwareBufferMs = persistedHardwareBufferMs;
            g_status.format[0] = L'\0';
            wcsncpy_s(g_status.selectedEndpointId, persistedEndpointId, _TRUNCATE);
            if (persistedIntent) {
                // Retire the failed attempt, not the user's AME preference.
                // The Agent receives this status and arms a fresh generation
                // for the next naturally opened song.
                g_status.enabledIntent = persistedIntent;
                g_status.state = RuntimeState::WaitingForStream;
                showError = true;
            } else {
                g_status.enabledIntent = 0;
                g_status.state = RuntimeState::Off;
            }
        }
        if (incoming.type == MessageType::SetEnabled) {
            WritePrivateProfileStringW(L"mod", L"mode",
                g_status.enabledIntent ? L"exclusive" : L"probe", BrokerIniPath().c_str());
        }
        g_status.senderPid = GetCurrentProcessId();
        GetSystemTimeAsFileTime(&g_status.timestampUtc);
        status = g_status;
    }
    // Broadcast delivers StatusChanged (including updated selectedEndpointId and
    // hardwareBufferMs) in strict FIFO order to all clients (UI and Agent).
    Broadcast(status, source);
    if (showError) ShowErrorDialogAsync(status.error, status.hresult, status.generation);
}

void ClientThread(HANDLE pipe) {
    Message hello{};
    if (!ReadMessageTimeout(pipe, hello, 5000) || hello.type != MessageType::Hello) {
        DisconnectNamedPipe(pipe);
        CloseHandle(pipe);
        return;
    }
    ULONG clientPid{};
    if (!GetNamedPipeClientProcessId(pipe, &clientPid) || clientPid != hello.senderPid) {
        Log(L"rejected pipe client with mismatched sender pid");
        DisconnectNamedPipe(pipe);
        CloseHandle(pipe);
        return;
    }
    Log(L"hello role=" + std::to_wstring(static_cast<unsigned>(hello.role)) +
        L" pid=" + std::to_wstring(hello.senderPid));
    auto client = std::make_shared<Client>(pipe, hello.role, hello.senderPid);
    Message initialStatus{};
    bool publishAgentBoundary = false;
    {
        std::lock_guard lock(g_mutex);
        const bool knownAgentPid = hello.role == Role::Agent &&
            std::any_of(g_clients.begin(), g_clients.end(), [&](const std::shared_ptr<Client>& existing) {
                return existing->role == Role::Agent && existing->pid == hello.senderPid;
            });
        if (hello.role == Role::Agent && !knownAgentPid) {
            // Runtime state is process-scoped. A newly spawned Agent must never
            // inherit Active/Initializing from a dead predecessor merely because
            // the broker is intentionally long-lived. Preserve the persisted
            // exclusive intent, but reset ownership to WaitingForStream until the
            // new Agent publishes its own lifecycle.
            ++g_status.generation;
            g_status.state = g_status.enabledIntent
                ? RuntimeState::WaitingForStream : RuntimeState::Off;
            g_status.error = ErrorCategory::None;
            g_status.hresult = S_OK;
            g_status.senderPid = GetCurrentProcessId();
            GetSystemTimeAsFileTime(&g_status.timestampUtc);
            publishAgentBoundary = true;
        }
        g_clients.push_back(client);
        initialStatus = g_status;
    }

    HANDLE writeEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    auto ack = NewMessage(MessageType::HelloAck, Role::Broker);
    ack.generation = initialStatus.generation;
    Log(L"write hello ack pid=" + std::to_wstring(hello.senderPid));
    if (!WriteMessageOverlapped(pipe, ack, writeEvent) ||
        !WriteMessageOverlapped(pipe, initialStatus, writeEvent)) {
        if (writeEvent) CloseHandle(writeEvent);
        RemoveClient(pipe);
        DisconnectNamedPipe(pipe);
        CloseHandle(pipe);
        return;
    }
    Log(L"hello complete pid=" + std::to_wstring(hello.senderPid));
    if (publishAgentBoundary) Broadcast(initialStatus, nullptr);

    // Send UI clients an initial chunked device list so the ComboBox can
    // populate without waiting for user interaction.
    if (hello.role == Role::Ui || hello.role == Role::Controller) {
        const auto listMessages = BuildEndpointListMessages();
        Log(L"sending endpoint list to UI pid=" + std::to_wstring(hello.senderPid) +
            L" chunks=" + std::to_wstring(listMessages.size()));
        for (const auto& listMsg : listMessages) {
            client->Enqueue(listMsg);
        }
    }

    AsyncMessageReader reader(pipe);
    if (reader.IsValid() && client->wakeEvent) {
        HANDLE waitHandles[3] = {reader.Event(), client->wakeEvent, g_shutdownEvent};
        const DWORD handleCount = g_shutdownEvent ? 3u : 2u;
        bool alive = true;
        while (alive && !g_shutdown.load(std::memory_order_acquire)) {
            // Drain all queued outbound messages in strict FIFO order.
            Message outbound{};
            while (client->PopOutbound(outbound)) {
                if (!WriteMessageOverlapped(pipe, outbound, writeEvent)) {
                    alive = false;
                    break;
                }
            }
            if (!alive) break;

            // Process any ready inbound message or arm overlapped ReadFile.
            Message incoming{};
            const auto poll = reader.Poll(incoming);
            if (poll == ReadPollResult::Disconnected) break;
            if (poll == ReadPollResult::MessageReady) {
                if (incoming.type == MessageType::Goodbye) break;
                if (incoming.type == MessageType::GetStatus) {
                    PublishStatus(pipe);
                    for (const auto& listMsg : BuildEndpointListMessages()) {
                        client->Enqueue(listMsg);
                    }
                } else {
                    HandleMessage(incoming, pipe);
                }
                continue;
            }

            const DWORD wait = WaitForMultipleObjects(handleCount, waitHandles, FALSE, INFINITE);
            if (wait == WAIT_OBJECT_0 + 2 || wait == WAIT_FAILED) break;
        }
        reader.CancelAndWait();
    }
    if (writeEvent) CloseHandle(writeEvent);
    RemoveClient(pipe);
    DisconnectNamedPipe(pipe);
    CloseHandle(pipe);
}

} // namespace

int wmain() {
    using namespace ammod::ipc;
    (void)SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    const auto sid = CurrentUserSid();
    if (sid.empty()) return 2;
    const auto mutexName = L"Local\\AMExclusive.Broker." + sid;
    HANDLE instanceMutex = CreateMutexW(nullptr, TRUE, mutexName.c_str());
    if (!instanceMutex) return 5;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(instanceMutex);
        return 0;
    }
    wchar_t savedMode[32]{};
    GetPrivateProfileStringW(L"mod", L"mode", L"probe", savedMode,
        static_cast<DWORD>(std::size(savedMode)), BrokerIniPath().c_str());
    g_status.enabledIntent = _wcsicmp(savedMode, L"exclusive") == 0 ? 1 : 0;
    g_status.hardwareBufferMs = ReadHardwareBufferMs();
    {
        const auto savedId = ReadSelectedEndpointId();
        wcsncpy_s(g_status.selectedEndpointId, savedId.c_str(), _TRUNCATE);
    }
    g_status.state = g_status.enabledIntent ? RuntimeState::WaitingForStream : RuntimeState::Off;
    Log(L"companion started pid=" + std::to_wstring(GetCurrentProcessId()) +
        L" persistedIntent=" + std::to_wstring(g_status.enabledIntent) +
        L" hardwareBufferMs=" + std::to_wstring(g_status.hardwareBufferMs));
    const auto pipeName = PipeName();
    PipeSecurity security;
    if (pipeName.empty() || !security.IsValid()) {
        std::wcerr << L"Unable to build current-user pipe security\n";
        CloseHandle(instanceMutex);
        return 2;
    }
    std::wcout << L"Broker ready: " << pipeName << L'\n';
    g_shutdownEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_endpointRefreshEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!g_shutdownEvent || !g_endpointRefreshEvent) {
        CloseHandle(instanceMutex);
        return 4;
    }
    if (HANDLE watcher = CreateThread(nullptr, 0, ProcessWatcher, nullptr, 0, nullptr)) {
        CloseHandle(watcher);
    } else {
        return 4;
    }
    if (HANDLE endpointWatcher = CreateThread(nullptr, 0, EndpointWatcherThread, nullptr, 0, nullptr)) {
        CloseHandle(endpointWatcher);
    }

    while (!g_shutdown.load(std::memory_order_acquire)) {
        HANDLE pipe = CreateNamedPipeW(
            pipeName.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT,
            PIPE_UNLIMITED_INSTANCES, 64 * 1024, 64 * 1024, 0, security.Attributes());
        if (pipe == INVALID_HANDLE_VALUE) return 3;
        if (!ConnectPipeOverlapped(pipe, g_shutdownEvent)) {
            CloseHandle(pipe);
            continue;
        }
        Log(L"accepted pipe client");
        std::thread(ClientThread, pipe).detach();
    }
    Log(L"companion shutdown complete");
    // No host remains. Terminate detached IPC workers without destructing mutexes under them.
    ExitProcess(0);
}
