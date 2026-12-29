#include "recorder.h"
#include <dwmapi.h>
#include <tlhelp32.h>
#include <shlobj.h>
#include <mmdeviceapi.h>
#include <functiondiscoverykeys_devpkey.h>
#include <wrl/client.h>
#include <map>

namespace rec {
using Microsoft::WRL::ComPtr;

// 以录制窗口主要所在的显示器为准。尚未选择画面时，用主屏作为初始上限。
Resolution displayLimit(const Source& src) {
    HMONITOR monitor=src.window ? MonitorFromWindow(src.window,MONITOR_DEFAULTTONEAREST) : src.monitor;
    if (!monitor) monitor=MonitorFromPoint({0,0},MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO info{sizeof info};
    if (!GetMonitorInfoW(monitor,&info)) return {};
    const auto& r=info.rcMonitor;
    return {int(r.right-r.left),int(r.bottom-r.top)};
}

Resolution captureSize(const Source& src) {
    if (src.monitor) return displayLimit(src);
    if (src.window && IsWindow(src.window) && !IsIconic(src.window)) {
        RECT r{};
        if (SUCCEEDED(DwmGetWindowAttribute(src.window,DWMWA_EXTENDED_FRAME_BOUNDS,&r,sizeof r))
            || GetWindowRect(src.window,&r))
            return {int(r.right-r.left),int(r.bottom-r.top)};
    }
    return {src.width,src.height};
}

// 跟随源时按比例缩至可用范围。显式尺寸不做静默裁剪，以便调用方回退至原录制设置。
Resolution resolveOutput(Resolution request,Resolution source,Resolution limit) {
    if (limit.width<2 || limit.height<2)
        throw Failure{L"显示器已断开，请重新选择录制画面。",S_OK};
    if (!request.native()) {
        if (request.width>limit.width || request.height>limit.height)
            throw Failure{L"输出分辨率超过当前显示器，请选择更低的分辨率。",S_OK};
        if (!fits(request,limit))
            throw Failure{L"输出尺寸不受支持，请选择有效的偶数宽高。",S_OK};
        return request;
    }
    if (source.width<2 || source.height<2)
        throw Failure{L"无法确定画面尺寸，请重新选择录制画面。",S_OK};
    double factor=std::min({1.,double(std::min(limit.width,4096))/source.width,
        double(std::min(limit.height,4096))/source.height,
        std::sqrt(9437184./(double(source.width)*source.height))});
    return {std::max(2,int(source.width*factor)&~1),std::max(2,int(source.height*factor)&~1)};
}

static uint64_t birthOf(HANDLE process) {
    FILETIME birth{}, end{}, kernel{}, user{};
    if (!GetProcessTimes(process, &birth, &end, &kernel, &user)) return 0;
    return (uint64_t(birth.dwHighDateTime) << 32) | birth.dwLowDateTime;
}

// 直接查询窗口对应的进程，不触发全进程扫描。
Program windowProgram(const Source& source) {
    DWORD pid{};
    if (!source.window || !GetWindowThreadProcessId(source.window, &pid) || pid != source.pid)
        return {};
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
    if (!h) return {};
    uint64_t birth = birthOf(h);
    wchar_t path[1024]{};
    DWORD length = ARRAYSIZE(path);
    wstring label = QueryFullProcessImageNameW(h, 0, path, &length) ?
        fs::path(path).filename().wstring() : source.label;
    CloseHandle(h);
    return {pid, label, birth};
}

// 进程编号会被系统复用，录制前同时核对进程的创建时间。
bool sameProgram(const Program& p) {
    if (!p.pid || !p.birth) return false;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, p.pid);
    if (!h) return false;
    bool same = WaitForSingleObject(h, 0) == WAIT_TIMEOUT && birthOf(h) == p.birth;
    CloseHandle(h);
    return same;
}

// 同一进程可能有多个独立窗口。按所有者链识别附属弹窗，不能只比较进程号。
enum class Popup { Unrelated, Attached, Independent };
static Popup popupKind(const Source& source,HWND hwnd) {
    DWORD pid{};
    auto thread=GetWindowThreadProcessId(hwnd,&pid);
    if (!thread || pid!=source.pid) return Popup::Unrelated;
    if (!(GetWindowLongPtrW(hwnd,GWL_STYLE)&WS_POPUP) &&
        !(GetWindowLongPtrW(hwnd,GWL_EXSTYLE)&WS_EX_TOOLWINDOW)) return Popup::Unrelated;
    if (GetAncestor(hwnd,GA_ROOTOWNER)==source.window) return Popup::Attached;

    // 系统原生菜单（#32768）可能没有窗口所有者，改查菜单所在的界面线程。
    if (GetClassLongPtrW(hwnd,GCW_ATOM)==32768) {
        GUITHREADINFO info{sizeof info};
        if (GetGUIThreadInfo(thread,&info) && info.hwndMenuOwner &&
            (GetAncestor(info.hwndMenuOwner,GA_ROOT)==source.window ||
             GetAncestor(info.hwndMenuOwner,GA_ROOTOWNER)==source.window)) return Popup::Attached;
    }
    return Popup::Independent;
}

bool isAttachedPopup(const Source& source,HWND hwnd) {
    return popupKind(source,hwnd)==Popup::Attached;
}

static bool frameBounds(HWND hwnd,RECT& rect) {
    return SUCCEEDED(DwmGetWindowAttribute(hwnd,DWMWA_EXTENDED_FRAME_BOUNDS,&rect,sizeof rect))
        || GetWindowRect(hwnd,&rect);
}

// 原生接口只能整组开关，需标记独立弹窗冲突。兼容路径则按实际归属逐个采集。
PopupLayout capturePopups(const Source& source) {
    struct Scan {
        const Source& source;
        RECT bounds{};
        PopupLayout layout{};
    } scan{source};
    if (!source.window || !frameBounds(source.window,scan.bounds)) return {};
    EnumWindows([](HWND hwnd,LPARAM data) -> BOOL {
        auto& scan=*reinterpret_cast<Scan*>(data);
        if (hwnd==scan.source.window) return FALSE;
        if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) return TRUE;
        auto kind=popupKind(scan.source,hwnd);
        RECT rect{},overlap{};
        if (kind==Popup::Unrelated || !frameBounds(hwnd,rect) ||
            !IntersectRect(&overlap,&scan.bounds,&rect)) return TRUE;
        DWORD cloaked{};
        DwmGetWindowAttribute(hwnd,DWMWA_CLOAKED,&cloaked,sizeof cloaked);
        if (cloaked) return TRUE;
        auto& layout=scan.layout;
        if (kind==Popup::Independent) layout.conflict=true;
        else if (layout.count<PopupLayout::capacity)
            layout.items[layout.count++]={hwnd,rect.left-scan.bounds.left,rect.top-scan.bounds.top};
        return TRUE;
    },reinterpret_cast<LPARAM>(&scan));
    return scan.layout;
}

std::vector<Source> windows() {
    std::vector<Source> result;
    EnumWindows([](HWND hwnd, LPARAM ptr) -> BOOL {
        DWORD pid{};
        GetWindowThreadProcessId(hwnd, &pid);
        if (!IsWindowVisible(hwnd) || pid == GetCurrentProcessId() || hwnd == GetShellWindow()
            || (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOOLWINDOW)) return TRUE;
        DWORD cloaked{};
        DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
        if (cloaked) return TRUE;
        wchar_t title[512]{};
        if (GetWindowTextW(hwnd, title, 512) < 1) return TRUE;
        RECT r{};
        if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof(r))))
            GetWindowRect(hwnd, &r);
        if (IsIconic(hwnd)) {
            WINDOWPLACEMENT place{sizeof(WINDOWPLACEMENT)};
            if (GetWindowPlacement(hwnd, &place)) r = place.rcNormalPosition;
        }
        if (r.right - r.left < 2 || r.bottom - r.top < 2) return TRUE;
        reinterpret_cast<std::vector<Source>*>(ptr)->push_back({
            hwnd, nullptr, pid, title, int(r.right - r.left), int(r.bottom - r.top)});
        return TRUE;
    }, reinterpret_cast<LPARAM>(&result));
    return result;
}

std::vector<Source> monitors() {
    std::vector<Source> result;
    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR h, HDC, LPRECT, LPARAM ptr) -> BOOL {
        MONITORINFOEXW info{};
        info.cbSize = sizeof info;
        if (GetMonitorInfoW(h, &info)) {
            auto r = info.rcMonitor;
            const int w = r.right - r.left, height = r.bottom - r.top;
            wstring id = info.szDevice;
            auto start = id.find_last_not_of(L"0123456789");
            wstring name = L"显示器 " + id.substr(start + 1);
            const bool primary = (info.dwFlags & MONITORINFOF_PRIMARY) != 0;
            if (primary) name += L"（主屏）";
            name += L"    " + std::to_wstring(w) + L" × " + std::to_wstring(height);
            auto& list = *reinterpret_cast<std::vector<Source>*>(ptr);
            list.insert(primary ? list.begin() : list.end(), Source{nullptr, h, 0, name, w, height});
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&result));
    return result;
}

std::vector<Program> programs() {
    std::vector<Program> list;
    std::map<DWORD,wstring> names;
    for (auto& w : windows()) names.try_emplace(w.pid, w.label);
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return list;
    PROCESSENTRY32W entry{sizeof entry};
    DWORD ownSession{};
    ProcessIdToSessionId(GetCurrentProcessId(), &ownSession);
    for (BOOL ok = Process32FirstW(snapshot, &entry); ok; ok = Process32NextW(snapshot, &entry)) {
        DWORD id = entry.th32ProcessID, session{};
        if (!id || id == GetCurrentProcessId() || !ProcessIdToSessionId(id, &session)
            || session != ownSession) continue;
        HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, id);
        if (!h) continue;
        auto born = birthOf(h);
        CloseHandle(h);
        if (!born) continue;
        wstring label = wstring(entry.szExeFile) + L"  ·  " + std::to_wstring(id);
        if (names.contains(id)) label += L"  ·  " + names.at(id);
        list.push_back({id, label, born});
    }
    CloseHandle(snapshot);
    // 优先列出有窗口的程序，保留没有窗口但会发声的后台进程。
    std::sort(list.begin(), list.end(), [&](const Program& a, const Program& b) {
        if (names.contains(a.pid) != names.contains(b.pid)) return names.contains(a.pid);
        return _wcsicmp(a.label.c_str(), b.label.c_str()) < 0;
    });
    return list;
}

std::vector<Device> microphones() {
    std::vector<Device> list{{L"", L"系统默认麦克风"}};
    ComPtr<IMMDeviceEnumerator> enumerator;
    ComPtr<IMMDeviceCollection> devices;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
        IID_PPV_ARGS(&enumerator))) || FAILED(enumerator->EnumAudioEndpoints(
        eCapture, DEVICE_STATE_ACTIVE, &devices))) return list;
    UINT count{};
    devices->GetCount(&count);
    for (UINT i = 0; i < count; ++i) {
        ComPtr<IMMDevice> device;
        ComPtr<IPropertyStore> props;
        LPWSTR id{};
        PROPVARIANT name{};
        if (SUCCEEDED(devices->Item(i, &device)) && device && SUCCEEDED(device->GetId(&id)) && id &&
            SUCCEEDED(device->OpenPropertyStore(STGM_READ, &props)) &&
            props && SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &name)) &&
            name.vt == VT_LPWSTR && name.pwszVal && *name.pwszVal)
            list.push_back({id, name.pwszVal});
        CoTaskMemFree(id);
        PropVariantClear(&name);
    }
    return list;
}

fs::path defaultDirectory() {
    PWSTR path{};
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Videos, KF_FLAG_DONT_VERIFY, nullptr, &path))) {
        fs::path videos{path};
        CoTaskMemFree(path);
        return videos / L"轻录屏";
    }
    CoTaskMemFree(path);
    return fs::current_path() / L"录制视频";
}
}
