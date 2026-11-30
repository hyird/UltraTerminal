#include "input.transport.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <optional>
#include <stdexcept>
#include <vector>

#include <windows.h>

#include <sddl.h>

#include "desktop.transport.h"
#include "handle.types.h"
#include "win32_platform.transport.h"

namespace ultraterimal::agent {
namespace {
constexpr DWORD kPreemptTimeoutMs = 3000;

bool runningAsLocalSystem() noexcept {
    HANDLE rawToken = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &rawToken)) {
        return false;
    }
    UniqueHandle token(rawToken);
    DWORD size = 0;
    (void)GetTokenInformation(token.get(), TokenUser, nullptr, 0, &size);
    if (!size || size > 4096) {
        return false;
    }
    std::vector<BYTE> bytes(size);
    if (!GetTokenInformation(token.get(), TokenUser, bytes.data(), size, &size)) {
        return false;
    }
    return IsWellKnownSid(reinterpret_cast<const TOKEN_USER*>(bytes.data())->User.Sid, WinLocalSystemSid) != FALSE;
}

HANDLE createInputMutex(const wchar_t* suffix, BOOL initialOwner) noexcept {
    if (runningAsLocalSystem()) {
        DWORD sessionId = 0;
        (void)ProcessIdToSessionId(GetCurrentProcessId(), &sessionId);
        const std::wstring globalName = L"Global\\UltraterimalDesktopInput" + std::wstring(suffix) + L"-" + std::to_wstring(sessionId);
        UniqueLocalMem<void> sd;
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = FALSE;
        if (ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;GA;;;SY)", SDDL_REVISION_1, sd.put(), nullptr)) {
            sa.lpSecurityDescriptor = sd.get();
        }
        HANDLE handle = CreateMutexW(sa.lpSecurityDescriptor ? &sa : nullptr, initialOwner, globalName.c_str());
        if (handle || GetLastError() != ERROR_ACCESS_DENIED) {
            return handle;
        }
    }
    const std::wstring localName = L"Local\\UltraterimalDesktopInput" + std::wstring(suffix);
    return CreateMutexW(nullptr, initialOwner, localName.c_str());
}

class ControlLease {
  public:
    ControlLease() {
        handle_.reset(createInputMutex(L"", TRUE));
        if (!handle_ || GetLastError() == ERROR_ALREADY_EXISTS) {
            throw std::runtime_error("Desktop write control is unavailable");
        }
    }
    ~ControlLease() { ReleaseMutex(handle_.get()); }

  private:
    UniqueHandle handle_;
};
class PreemptLease {
  public:
    PreemptLease() {
        handle_.reset(createInputMutex(L"Preempt", FALSE));
        if (!handle_) {
            throw std::runtime_error("Desktop write control is unavailable");
        }
        const DWORD wait = WaitForSingleObject(handle_.get(), kPreemptTimeoutMs);
        if (wait != WAIT_OBJECT_0 && wait != WAIT_ABANDONED) {
            throw std::runtime_error("Desktop write control is unavailable");
        }
    }
    ~PreemptLease() { ReleaseMutex(handle_.get()); }

  private:
    UniqueHandle handle_;
};
class PreemptObserver {
  public:
    class Guard {
      public:
        Guard(const PreemptObserver* observer, DWORD timeoutMs) noexcept : mutex_(observer ? observer->handle_.get() : nullptr) {
            if (mutex_) {
                const DWORD wait = WaitForSingleObject(mutex_, timeoutMs);
                acquired_ = wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED;
            }
        }
        ~Guard() {
            if (acquired_) {
                ReleaseMutex(mutex_);
            }
        }
        Guard(const Guard&) = delete;
        Guard& operator=(const Guard&) = delete;
        bool acquired() const noexcept { return acquired_; }

      private:
        HANDLE mutex_;
        bool acquired_ = false;
    };

    PreemptObserver() {
        handle_.reset(createInputMutex(L"Preempt", FALSE));
        if (!handle_) {
            throw std::runtime_error("Cannot observe desktop preemption");
        }
    }
    Guard lock(DWORD timeoutMs) const noexcept { return Guard(this, timeoutMs); }

  private:
    UniqueHandle handle_;
};
ScopedDpiContext requireDpiContext() {
    ScopedDpiContext dpi;
    if (!dpi.valid()) {
        throw std::runtime_error("Cannot select physical desktop coordinates");
    }
    return dpi;
}
struct VirtualDesktop {
    int left = GetSystemMetrics(SM_XVIRTUALSCREEN), top = GetSystemMetrics(SM_YVIRTUALSCREEN);
    int width = GetSystemMetrics(SM_CXVIRTUALSCREEN), height = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    bool operator==(const VirtualDesktop&) const = default;
};
INPUT keyInput(std::uint32_t code, bool pressed) {
    const auto key = static_cast<WORD>(code & 0xff);
    const bool extended = code == 0x10d || key == VK_RCONTROL || key == VK_RMENU || key == VK_DIVIDE || key == VK_NUMLOCK ||
                          key == VK_CANCEL || key == VK_SNAPSHOT || key == VK_LWIN || key == VK_RWIN || key == VK_APPS ||
                          (key >= VK_PRIOR && key <= VK_DOWN) || key == VK_INSERT || key == VK_DELETE;
    INPUT input{};
    input.type = INPUT_KEYBOARD;
    input.ki.wVk = key;
    input.ki.wScan = static_cast<WORD>(MapVirtualKeyW(key, MAPVK_VK_TO_VSC));
    input.ki.dwExtraInfo = kDesktopInputMarker;
    input.ki.dwFlags = (extended ? KEYEVENTF_EXTENDEDKEY : 0U) | (pressed ? 0U : KEYEVENTF_KEYUP);
    return input;
}
constexpr std::array<int, 5> kButtonKeys{VK_LBUTTON, VK_MBUTTON, VK_RBUTTON, VK_XBUTTON1, VK_XBUTTON2};
INPUT buttonInput(std::uint32_t code, bool pressed) {
    constexpr std::array<DWORD, 5> down{MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_MIDDLEDOWN, MOUSEEVENTF_RIGHTDOWN, MOUSEEVENTF_XDOWN, MOUSEEVENTF_XDOWN};
    constexpr std::array<DWORD, 5> up{MOUSEEVENTF_LEFTUP, MOUSEEVENTF_MIDDLEUP, MOUSEEVENTF_RIGHTUP, MOUSEEVENTF_XUP, MOUSEEVENTF_XUP};
    INPUT input{};
    input.type = INPUT_MOUSE;
    input.mi.dwExtraInfo = kDesktopInputMarker;
    input.mi.dwFlags = pressed ? down[code] : up[code];
    if (code >= 3) {
        input.mi.mouseData = code == 3 ? XBUTTON1 : XBUTTON2;
    }
    return input;
}
LONG normalized(std::int64_t position, std::int64_t origin, int extent) {
    // Target the pixel center to avoid rounding into a neighboring physical pixel.
    return static_cast<LONG>(std::clamp(((position - origin) * 65536 + 32768) / extent, std::int64_t{0}, std::int64_t{65535}));
}
} // namespace
struct DesktopInput::State {
    std::optional<ControlLease> exclusiveLease;
    std::optional<PreemptLease> preemptLease;
    std::optional<PreemptObserver> preemptObserver;
    std::array<bool, 512> keys{};
    std::array<bool, 5> buttons{};
    std::int32_t left, top;
    std::uint32_t width, height;
    VirtualDesktop desktop;
    DWORD thread = GetCurrentThreadId();
    std::uint64_t desktopGeneration = 0;
    std::chrono::steady_clock::time_point lastDesktopCheck{};
    bool stale = false;

    State(std::int32_t x, std::int32_t y, std::uint32_t w, std::uint32_t h, Ownership ownership) : left(x), top(y), width(w), height(h) {
        if (!width || !height || width > 16384 || height > 16384) {
            throw std::invalid_argument("Input display dimensions are invalid");
        }
        if (ownership == Ownership::kExclusive) {
            exclusiveLease.emplace();
            preemptObserver.emplace();
        } else {
            preemptLease.emplace();
        }
        desktopGeneration = requireInputDesktop();
        const auto dpi = requireDpiContext();
        desktop = VirtualDesktop{};
        lastDesktopCheck = std::chrono::steady_clock::now();
        if (desktop.width <= 0 || desktop.height <= 0 ||
            left < desktop.left || top < desktop.top || static_cast<std::int64_t>(left) + width > static_cast<std::int64_t>(desktop.left) + desktop.width ||
            static_cast<std::int64_t>(top) + height > static_cast<std::int64_t>(desktop.top) + desktop.height) {
            throw DesktopChanged("Input display is outside the virtual desktop");
        }
    }
    void requireThread() const {
        if (GetCurrentThreadId() != thread) {
            throw std::logic_error("Desktop input belongs to its creating thread");
        }
    }
    bool submitOrMarkStale(INPUT input) {
        if (input.type == INPUT_MOUSE) {
            input.mi.dwExtraInfo = kDesktopInputMarker;
        }
        {
            const auto dpi = requireDpiContext();
            if (SendInput(1, &input, sizeof(input)) == 1) {
                return true;
            }
        }
        bool switched = false;
        try {
            if (requireInputDesktop() != desktopGeneration) {
                switched = true;
            }
        } catch (const DesktopChanged&) {
            switched = true;
        }
        if (!switched) {
            const auto dpi = requireDpiContext();
            if (!(desktop == VirtualDesktop{})) {
                switched = true;
            }
        }
        if (switched) {
            stale = true;
            try {
                release();
            } catch (...) {
            }
            return false;
        }
        throw std::runtime_error("Windows rejected desktop input");
    }
    void release() {
        requireThread();
        if (std::none_of(keys.begin(), keys.end(), [](bool held) { return held; }) &&
            std::none_of(buttons.begin(), buttons.end(), [](bool held) { return held; })) {
            return;
        }
        std::vector<INPUT> inputs;
        std::vector<bool*> owned;
        inputs.reserve(keys.size() + buttons.size());
        owned.reserve(keys.size() + buttons.size());
        for (std::uint32_t code = 0; code < keys.size(); ++code) {
            if (keys[code]) {
                inputs.push_back(keyInput(code, false));
                owned.push_back(&keys[code]);
            }
        }
        for (std::uint32_t code = 0; code < buttons.size(); ++code) {
            if (buttons[code]) {
                inputs.push_back(buttonInput(code, false));
                owned.push_back(&buttons[code]);
            }
        }
        const PreemptObserver::Guard guard(preemptObserver ? &*preemptObserver : nullptr, kPreemptTimeoutMs);
        const auto dpi = requireDpiContext();
        const auto count = SendInput(static_cast<UINT>(inputs.size()), inputs.data(), sizeof(INPUT));
        for (std::size_t i = 0; i < count; ++i) {
            *owned[i] = false;
        }
        if (count != inputs.size()) {
            throw std::runtime_error("Windows could not release all owned input");
        }
    }
    void apply(const wire::InputEvent& event) {
        requireThread();
        if (!protocol::validateInputEvent(event)) {
            throw std::invalid_argument("Invalid desktop input event");
        }
        if (event.kind() == wire::InputEvent::RELEASE_ALL) {
            release();
            return;
        }
        const PreemptObserver::Guard guard(preemptObserver ? &*preemptObserver : nullptr, 0);
        if (preemptObserver && !guard.acquired()) {
            return;
        }
        // Wait for the video owner to publish a new configuration and recreate
        // this input binding. Never apply coordinates from the previous desktop.
        const auto now = std::chrono::steady_clock::now();
        const bool verifyDesktop = event.kind() != wire::InputEvent::POINTER_MOVE ||
                                   now - lastDesktopCheck >= std::chrono::milliseconds(100);
        if (verifyDesktop) {
            try {
                if (requireInputDesktop() != desktopGeneration) {
                    stale = true;
                }
            } catch (const DesktopChanged&) {
                stale = true;
            }
            if (stale) {
                try {
                    release();
                } catch (...) {
                }
                return;
            }
            const auto dpi = requireDpiContext();
            if (!(desktop == VirtualDesktop{})) {
                stale = true;
                try {
                    release();
                } catch (...) {
                }
                return;
            }
            lastDesktopCheck = now;
        } else if (stale) {
            try {
                release();
            } catch (...) {
            }
            return;
        }
        INPUT input{};
        input.type = INPUT_MOUSE;
        switch (event.kind()) {
        case wire::InputEvent::POINTER_MOVE:
            if (static_cast<std::uint32_t>(event.x()) >= width || static_cast<std::uint32_t>(event.y()) >= height) {
                throw std::invalid_argument("Pointer is outside the selected display");
            }
            input.mi.dx = normalized(static_cast<std::int64_t>(left) + event.x(), desktop.left, desktop.width);
            input.mi.dy = normalized(static_cast<std::int64_t>(top) + event.y(), desktop.top, desktop.height);
            input.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
            (void)submitOrMarkStale(input);
            break;
        case wire::InputEvent::KEY: {
            auto& held = keys[event.code()];
            if (!event.pressed() && !held) {
                return;
            }
            if (event.pressed() && !held && (GetAsyncKeyState(static_cast<int>(event.code() & 0xff)) & 0x8000)) {
                return;
            }
            if (submitOrMarkStale(keyInput(event.code(), event.pressed()))) {
                held = event.pressed();
            }
            break;
        }
        case wire::InputEvent::BUTTON: {
            auto& held = buttons[event.code()];
            if (!event.pressed() && !held) {
                return;
            }
            if (event.pressed() && !held && (GetAsyncKeyState(kButtonKeys[event.code()]) & 0x8000)) {
                return;
            }
            if (held == event.pressed()) {
                return;
            }
            if (submitOrMarkStale(buttonInput(event.code(), event.pressed()))) {
                held = event.pressed();
            }
            break;
        }
        case wire::InputEvent::WHEEL:
            input.mi.dwFlags = event.code() ? MOUSEEVENTF_HWHEEL : MOUSEEVENTF_WHEEL;
            input.mi.mouseData = static_cast<DWORD>(event.wheel_delta());
            (void)submitOrMarkStale(input);
            break;
        default:
            throw std::invalid_argument("Unsupported desktop input event");
        }
    }
};
DesktopInput::DesktopInput(std::int32_t left, std::int32_t top, std::uint32_t width, std::uint32_t height, Ownership ownership)
    : state_(std::make_unique<State>(left, top, width, height, ownership)) {}
DesktopInput::~DesktopInput() {
    try {
        state_->release();
    } catch (...) { /* Best effort during desktop/session teardown. */
    }
}
void DesktopInput::apply(const wire::InputEvent& event) { state_->apply(event); }
void DesktopInput::injectButton(std::uint32_t code, bool pressed) {
    state_->requireThread();
    if (code >= state_->buttons.size()) {
        throw std::invalid_argument("Invalid mouse button");
    }
    (void)state_->submitOrMarkStale(buttonInput(code, pressed));
}
void DesktopInput::releaseAll() { state_->release(); }
bool DesktopInput::needsRebind() const {
    state_->requireThread();
    return state_->stale;
}
} // namespace ultraterimal::agent
