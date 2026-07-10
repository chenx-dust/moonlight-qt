#include "wintouchpad.h"

#ifdef Q_OS_WIN32

#include "input.h"

#include <Windows.h>
#include <hidsdi.h>

#include <SDL_syswm.h>
#include <SDL_system.h>

#include <algorithm>
#include <map>
#include <memory>
#include <unordered_map>
#include <vector>

namespace {

struct RawContact
{
    uint32_t pointerId;
    float x;
    float y;
    float pressure;
    bool touching;
};

struct PartialContact
{
    bool hasTipSwitch = false;
    bool tipSwitch = false;
    bool hasPointerId = false;
    bool hasX = false;
    bool hasY = false;
    bool hasPressure = false;
    uint32_t pointerId = 0;
    ULONG x = 0;
    ULONG y = 0;
    LONG xMin = 0;
    LONG xMax = 0;
    LONG yMin = 0;
    LONG yMax = 0;
    ULONG pressure = 0;
    LONG pressureMin = 0;
    LONG pressureMax = 0;
};

struct ParsedReport
{
    bool hasContactCount = false;
    uint32_t contactCount = 0;
    bool hasScanTime = false;
    uint32_t scanTime = 0;
    std::vector<RawContact> contacts;
};

static USAGE getValueCapUsage(const HIDP_VALUE_CAPS& cap)
{
    return cap.IsRange ? cap.Range.UsageMin : cap.NotRange.Usage;
}

static bool buttonCapContainsUsage(const HIDP_BUTTON_CAPS& cap, USAGE usage)
{
    if (cap.IsRange) {
        return usage >= cap.Range.UsageMin && usage <= cap.Range.UsageMax;
    }

    return cap.NotRange.Usage == usage;
}

static float normalizeAxis(ULONG value, LONG minimum, LONG maximum)
{
    if (maximum <= minimum) {
        return 0.0f;
    }

    double normalized = (static_cast<double>(value) - minimum) /
                        (static_cast<double>(maximum) - minimum);
    return static_cast<float>(std::clamp(normalized, 0.0, 1.0));
}

static QString getRawInputDeviceName(HANDLE device)
{
    UINT length = 0;
    if (GetRawInputDeviceInfoW(device, RIDI_DEVICENAME, nullptr, &length) == static_cast<UINT>(-1) ||
            length == 0) {
        return QStringLiteral("unknown");
    }

    std::vector<wchar_t> name(length + 1);
    if (GetRawInputDeviceInfoW(device, RIDI_DEVICENAME, name.data(), &length) == static_cast<UINT>(-1)) {
        return QStringLiteral("unknown");
    }

    return QString::fromWCharArray(name.data());
}

}

class WindowsTouchpadInput::Impl
{
public:
    struct DeviceState
    {
        HANDLE handle = nullptr;
        QString name;
        std::vector<BYTE> preparsedData;
        std::vector<HIDP_BUTTON_CAPS> buttonCaps;
        std::vector<HIDP_VALUE_CAPS> valueCaps;
        uint32_t pendingContactCount = 0;
        bool pendingFrame = false;
        uint32_t pendingScanTime = 0;
        bool pendingHasScanTime = false;
        uint32_t completedScanTime = 0;
        bool completedHasScanTime = false;
        std::map<uint32_t, RawContact> pendingContacts;

        PHIDP_PREPARSED_DATA preparsed() const
        {
            return reinterpret_cast<PHIDP_PREPARSED_DATA>(
                    const_cast<BYTE*>(preparsedData.data()));
        }
    };

    explicit Impl(SdlInputHandler* owner)
        : inputHandler(owner),
          hwnd(nullptr),
          initialized(false),
          receivedInput(false),
          rawInputMessageCount(0),
          parsedFrameCount(0),
          invalidDeviceLogged(false),
          incompleteFrameLogged(false),
          zeroCountContinuationLogged(false),
          tipReleaseLogged(false)
    {
    }

    bool initialize(SDL_Window* window)
    {
        if (initialized) {
            return true;
        }

        SDL_SysWMinfo windowInfo;
        SDL_VERSION(&windowInfo.version);
        if (!SDL_GetWindowWMInfo(window, &windowInfo) ||
                windowInfo.subsystem != SDL_SYSWM_WINDOWS) {
            SDL_LogWarn(SDL_LOG_CATEGORY_INPUT,
                        "Windows touchpad Raw Input unavailable: SDL window has no HWND");
            return false;
        }

        hwnd = windowInfo.info.win.window;
        enumerateTouchpads();

        RAWINPUTDEVICE device = {};
        device.usUsagePage = HID_USAGE_PAGE_DIGITIZER;
        device.usUsage = HID_USAGE_DIGITIZER_TOUCH_PAD;
        device.dwFlags = RIDEV_DEVNOTIFY;
        device.hwndTarget = hwnd;
        if (!RegisterRawInputDevices(&device, 1, sizeof(device))) {
            SDL_LogWarn(SDL_LOG_CATEGORY_INPUT,
                        "Windows touchpad Raw Input registration failed: error=%lu",
                        GetLastError());
            hwnd = nullptr;
            return false;
        }

        SDL_SetWindowsMessageHook(WindowsTouchpadInput::messageHook, this);
        initialized = true;
        SDL_LogInfo(SDL_LOG_CATEGORY_INPUT,
                    "Windows touchpad Raw Input registered: hwnd=%p devices=%d",
                    hwnd,
                    static_cast<int>(devices.size()));
        return true;
    }

    void shutdown()
    {
        if (!initialized) {
            return;
        }

        SDL_SetWindowsMessageHook(nullptr, nullptr);

        RAWINPUTDEVICE device = {};
        device.usUsagePage = HID_USAGE_PAGE_DIGITIZER;
        device.usUsage = HID_USAGE_DIGITIZER_TOUCH_PAD;
        device.dwFlags = RIDEV_REMOVE;
        device.hwndTarget = nullptr;
        if (!RegisterRawInputDevices(&device, 1, sizeof(device))) {
            SDL_LogWarn(SDL_LOG_CATEGORY_INPUT,
                        "Windows touchpad Raw Input removal failed: error=%lu",
                        GetLastError());
        }

        devices.clear();
        initialized = false;
        hwnd = nullptr;
    }

    void handleMessage(void* messageHwnd, unsigned int message,
                       Uint64 wParam, Sint64 lParam)
    {
        if (!initialized || messageHwnd != hwnd) {
            return;
        }

        if (message == WM_INPUT) {
            handleRawInput(reinterpret_cast<HRAWINPUT>(lParam));
        }
        else if (message == WM_INPUT_DEVICE_CHANGE) {
            HANDLE device = reinterpret_cast<HANDLE>(lParam);
            if (wParam == GIDC_REMOVAL) {
                devices.erase(reinterpret_cast<uintptr_t>(device));
                inputHandler->cancelWindowsTouchpadContacts();
            }
            enumerateTouchpads();
        }
    }

    bool hasReceivedInput() const
    {
        return receivedInput;
    }

private:
    void enumerateTouchpads()
    {
        UINT count = 0;
        if (GetRawInputDeviceList(nullptr, &count, sizeof(RAWINPUTDEVICELIST)) != 0) {
            SDL_LogWarn(SDL_LOG_CATEGORY_INPUT,
                        "Windows touchpad enumeration failed: error=%lu",
                        GetLastError());
            return;
        }

        std::vector<RAWINPUTDEVICELIST> deviceList(count);
        if (count > 0 &&
                GetRawInputDeviceList(deviceList.data(), &count,
                                      sizeof(RAWINPUTDEVICELIST)) == static_cast<UINT>(-1)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_INPUT,
                        "Windows touchpad device list failed: error=%lu",
                        GetLastError());
            return;
        }

        int touchpadCount = 0;
        for (UINT i = 0; i < count; i++) {
            if (deviceList[i].dwType != RIM_TYPEHID) {
                continue;
            }

            RID_DEVICE_INFO info = {};
            info.cbSize = sizeof(info);
            UINT infoSize = sizeof(info);
            if (GetRawInputDeviceInfoW(deviceList[i].hDevice, RIDI_DEVICEINFO,
                                       &info, &infoSize) == static_cast<UINT>(-1) ||
                    info.dwType != RIM_TYPEHID ||
                    info.hid.usUsagePage != HID_USAGE_PAGE_DIGITIZER ||
                    info.hid.usUsage != HID_USAGE_DIGITIZER_TOUCH_PAD) {
                continue;
            }

            touchpadCount++;
            uintptr_t key = reinterpret_cast<uintptr_t>(deviceList[i].hDevice);
            if (devices.find(key) == devices.end()) {
                std::unique_ptr<DeviceState> state = createDeviceState(deviceList[i].hDevice);
                if (state) {
                    SDL_LogInfo(SDL_LOG_CATEGORY_INPUT,
                                "Windows Precision Touchpad detected: handle=%p name=%s",
                                deviceList[i].hDevice,
                                qPrintable(state->name));
                    devices.emplace(key, std::move(state));
                }
            }
        }

        SDL_LogInfo(SDL_LOG_CATEGORY_INPUT,
                    "Windows Precision Touchpad enumeration: devices=%d",
                    touchpadCount);
    }

    std::unique_ptr<DeviceState> createDeviceState(HANDLE device)
    {
        UINT preparsedSize = 0;
        GetRawInputDeviceInfoW(device, RIDI_PREPARSEDDATA, nullptr, &preparsedSize);
        if (preparsedSize == 0) {
            return nullptr;
        }

        auto state = std::make_unique<DeviceState>();
        state->handle = device;
        state->name = getRawInputDeviceName(device);
        state->preparsedData.resize(preparsedSize);
        if (GetRawInputDeviceInfoW(device, RIDI_PREPARSEDDATA,
                                   state->preparsedData.data(), &preparsedSize) != preparsedSize) {
            return nullptr;
        }

        HIDP_CAPS caps = {};
        if (HidP_GetCaps(state->preparsed(), &caps) != HIDP_STATUS_SUCCESS ||
                caps.UsagePage != HID_USAGE_PAGE_DIGITIZER ||
                caps.Usage != HID_USAGE_DIGITIZER_TOUCH_PAD) {
            SDL_LogWarn(SDL_LOG_CATEGORY_INPUT,
                        "Windows touchpad HID capabilities unavailable: name=%s",
                        qPrintable(state->name));
            return nullptr;
        }

        if (caps.NumberInputButtonCaps > 0) {
            USHORT buttonCapsLength = caps.NumberInputButtonCaps;
            state->buttonCaps.resize(buttonCapsLength);
            if (HidP_GetButtonCaps(HidP_Input, state->buttonCaps.data(),
                                   &buttonCapsLength, state->preparsed()) != HIDP_STATUS_SUCCESS) {
                SDL_LogWarn(SDL_LOG_CATEGORY_INPUT,
                            "Windows touchpad button capabilities unavailable: name=%s",
                            qPrintable(state->name));
                return nullptr;
            }
            state->buttonCaps.resize(buttonCapsLength);
        }

        USHORT valueCapsLength = caps.NumberInputValueCaps;
        if (valueCapsLength == 0) {
            SDL_LogWarn(SDL_LOG_CATEGORY_INPUT,
                        "Windows touchpad has no HID value capabilities: name=%s",
                        qPrintable(state->name));
            return nullptr;
        }
        state->valueCaps.resize(valueCapsLength);
        if (HidP_GetValueCaps(HidP_Input, state->valueCaps.data(),
                              &valueCapsLength, state->preparsed()) != HIDP_STATUS_SUCCESS) {
            return nullptr;
        }
        state->valueCaps.resize(valueCapsLength);

        SDL_LogInfo(SDL_LOG_CATEGORY_INPUT,
                    "Windows touchpad HID capabilities: name=%s inputReportBytes=%u buttonCaps=%u valueCaps=%u",
                    qPrintable(state->name), caps.InputReportByteLength,
                    static_cast<unsigned int>(state->buttonCaps.size()),
                    static_cast<unsigned int>(state->valueCaps.size()));

        std::sort(state->valueCaps.begin(), state->valueCaps.end(),
                  [](const HIDP_VALUE_CAPS& left, const HIDP_VALUE_CAPS& right) {
            if (left.LinkCollection != right.LinkCollection) {
                return left.LinkCollection < right.LinkCollection;
            }
            return getValueCapUsage(left) < getValueCapUsage(right);
        });
        return state;
    }

    DeviceState* getDeviceState(HANDLE device)
    {
        uintptr_t key = reinterpret_cast<uintptr_t>(device);
        auto existing = devices.find(key);
        if (existing != devices.end()) {
            return existing->second.get();
        }

        std::unique_ptr<DeviceState> state = createDeviceState(device);
        if (!state) {
            return nullptr;
        }

        DeviceState* result = state.get();
        SDL_LogInfo(SDL_LOG_CATEGORY_INPUT,
                    "Windows Precision Touchpad opened: handle=%p name=%s",
                    device, qPrintable(state->name));
        devices.emplace(key, std::move(state));
        return result;
    }

    bool parseReport(DeviceState& device, const BYTE* report,
                     ULONG reportLength, ParsedReport& parsed)
    {
        std::map<USHORT, PartialContact> partialContacts;
        bool anyValue = false;

        for (const HIDP_BUTTON_CAPS& cap : device.buttonCaps) {
            if (cap.UsagePage != HID_USAGE_PAGE_DIGITIZER ||
                    cap.LinkCollection == 0 ||
                    !buttonCapContainsUsage(cap, HID_USAGE_DIGITIZER_TIP_SWITCH)) {
                continue;
            }

            USAGE usages[16];
            ULONG usageCount = static_cast<ULONG>(std::size(usages));
            NTSTATUS status = HidP_GetUsages(
                    HidP_Input, cap.UsagePage, cap.LinkCollection,
                    usages, &usageCount, device.preparsed(),
                    reinterpret_cast<PCHAR>(const_cast<BYTE*>(report)), reportLength);
            if (status != HIDP_STATUS_SUCCESS) {
                continue;
            }

            PartialContact& partial = partialContacts[cap.LinkCollection];
            partial.hasTipSwitch = true;
            partial.tipSwitch = std::find(usages, usages + usageCount,
                                          HID_USAGE_DIGITIZER_TIP_SWITCH) != usages + usageCount;
        }

        for (const HIDP_VALUE_CAPS& cap : device.valueCaps) {
            USAGE usage = getValueCapUsage(cap);
            ULONG value = 0;
            if (HidP_GetUsageValue(HidP_Input, cap.UsagePage,
                                   cap.LinkCollection, usage, &value,
                                   device.preparsed(),
                                   reinterpret_cast<PCHAR>(const_cast<BYTE*>(report)),
                                   reportLength) != HIDP_STATUS_SUCCESS) {
                continue;
            }

            anyValue = true;
            if (cap.UsagePage == HID_USAGE_PAGE_DIGITIZER &&
                    usage == HID_USAGE_DIGITIZER_CONTACT_COUNT) {
                parsed.hasContactCount = true;
                parsed.contactCount = value;
            }
            else if (cap.UsagePage == HID_USAGE_PAGE_DIGITIZER &&
                     usage == HID_USAGE_DIGITIZER_SCAN_TIME) {
                parsed.hasScanTime = true;
                parsed.scanTime = value;
            }
            else if (cap.LinkCollection != 0) {
                PartialContact& partial = partialContacts[cap.LinkCollection];
                if (cap.UsagePage == HID_USAGE_PAGE_DIGITIZER &&
                        usage == HID_USAGE_DIGITIZER_CONTACT_IDENTIFIER) {
                    partial.hasPointerId = true;
                    partial.pointerId = value;
                }
                else if (cap.UsagePage == HID_USAGE_PAGE_DIGITIZER &&
                         usage == HID_USAGE_DIGITIZER_TIP_PRESSURE) {
                    partial.hasPressure = true;
                    partial.pressure = value;
                    partial.pressureMin = cap.LogicalMin;
                    partial.pressureMax = cap.LogicalMax;
                }
                else if (cap.UsagePage == HID_USAGE_PAGE_GENERIC &&
                         usage == HID_USAGE_GENERIC_X) {
                    partial.hasX = true;
                    partial.x = value;
                    partial.xMin = cap.LogicalMin;
                    partial.xMax = cap.LogicalMax;
                }
                else if (cap.UsagePage == HID_USAGE_PAGE_GENERIC &&
                         usage == HID_USAGE_GENERIC_Y) {
                    partial.hasY = true;
                    partial.y = value;
                    partial.yMin = cap.LogicalMin;
                    partial.yMax = cap.LogicalMax;
                }
            }
        }

        for (const auto& entry : partialContacts) {
            const PartialContact& partial = entry.second;
            if (!partial.hasPointerId || !partial.hasX || !partial.hasY) {
                continue;
            }

            // Contact Count includes contacts whose Tip Switch is clear. Those
            // entries are the explicit final report for a lifted finger and
            // must participate in frame completion so an Up event is emitted.
            parsed.contacts.push_back({
                partial.pointerId,
                normalizeAxis(partial.x, partial.xMin, partial.xMax),
                normalizeAxis(partial.y, partial.yMin, partial.yMax),
                partial.hasPressure ?
                    normalizeAxis(partial.pressure, partial.pressureMin, partial.pressureMax) :
                    0.0f,
                !partial.hasTipSwitch || partial.tipSwitch,
            });
        }

        return anyValue;
    }

    void consumeReport(DeviceState& device, const BYTE* report, ULONG reportLength)
    {
        ParsedReport parsed;
        if (!parseReport(device, report, reportLength, parsed)) {
            return;
        }

        if (!parsed.hasContactCount && !device.pendingFrame) {
            return;
        }

        const bool samePendingScan = device.pendingFrame &&
                (!parsed.hasScanTime || !device.pendingHasScanTime ||
                 parsed.scanTime == device.pendingScanTime);
        const bool sameCompletedScan = !device.pendingFrame &&
                parsed.hasScanTime && device.completedHasScanTime &&
                parsed.scanTime == device.completedScanTime;
        const bool zeroCountContinuation = parsed.hasContactCount &&
                parsed.contactCount == 0 && samePendingScan;

        // Precision Touchpads using hybrid reports put the total contact count
        // in the first report and zero in continuation reports for the same
        // scan. A zero here does not mean that all contacts were released.
        if (zeroCountContinuation && !zeroCountContinuationLogged) {
            SDL_LogInfo(SDL_LOG_CATEGORY_INPUT,
                        "Windows touchpad zero contact-count continuation preserved: scanTime=%u expected=%u received=%u",
                        device.pendingHasScanTime ? device.pendingScanTime : 0,
                        device.pendingContactCount,
                        static_cast<unsigned int>(device.pendingContacts.size()));
            zeroCountContinuationLogged = true;
        }

        // When the local five-contact limit completes a frame before all HID
        // continuation reports arrive, discard remaining reports that still
        // contain contacts from that scan. A truly empty report must continue
        // through as the all-up frame even if the device reuses its scan time.
        if (parsed.hasContactCount && parsed.contactCount == 0 && sameCompletedScan &&
                !parsed.contacts.empty()) {
            return;
        }

        bool startsNewFrame = !device.pendingFrame && parsed.hasContactCount;
        if (parsed.hasContactCount && parsed.hasScanTime && device.pendingHasScanTime &&
                parsed.scanTime != device.pendingScanTime) {
            if (!incompleteFrameLogged) {
                SDL_LogWarn(SDL_LOG_CATEGORY_INPUT,
                            "Windows touchpad dropped an incomplete HID frame: expected=%u received=%u",
                            device.pendingContactCount,
                            static_cast<unsigned int>(device.pendingContacts.size()));
                incompleteFrameLogged = true;
            }
            startsNewFrame = true;
        }
        if (startsNewFrame) {
            device.pendingContacts.clear();
            device.pendingContactCount = parsed.contactCount;
            device.pendingFrame = true;
            device.pendingHasScanTime = parsed.hasScanTime;
            device.pendingScanTime = parsed.scanTime;
        }
        else if (parsed.hasContactCount && !zeroCountContinuation) {
            device.pendingContactCount = parsed.contactCount;
        }

        const size_t expectedContacts = std::min<size_t>(
                device.pendingContactCount, MAX_TOUCHPAD_FRAME_CONTACTS);
        for (const RawContact& contact : parsed.contacts) {
            // Parallel reports leave the logical collections after Contact
            // Count invalid. Hybrid reports use all collections until the
            // total declared by the first report has been accumulated.
            if (device.pendingContacts.size() >= expectedContacts) {
                break;
            }

            // Contact IDs are unique within a hardware frame. Keeping the
            // first occurrence prevents an unused parallel-report slot (often
            // zero-filled with Contact ID 0 and Tip clear) from overwriting the
            // real first contact, which also commonly uses ID 0.
            device.pendingContacts.emplace(contact.pointerId, contact);
        }

        if (expectedContacts == 0 ||
                device.pendingContacts.size() >= expectedContacts) {
            std::vector<uint32_t> pointerIds;
            std::vector<float> x;
            std::vector<float> y;
            std::vector<float> pressure;
            std::vector<uint8_t> touching;
            size_t count = expectedContacts;
            pointerIds.reserve(count);
            x.reserve(count);
            y.reserve(count);
            pressure.reserve(count);
            touching.reserve(count);

            for (const auto& entry : device.pendingContacts) {
                if (pointerIds.size() >= count) {
                    break;
                }
                pointerIds.push_back(entry.second.pointerId);
                x.push_back(entry.second.x);
                y.push_back(entry.second.y);
                pressure.push_back(entry.second.pressure);
                touching.push_back(entry.second.touching ? 1 : 0);
            }

            const size_t touchingCount = static_cast<size_t>(std::count(
                    touching.cbegin(), touching.cend(), static_cast<uint8_t>(1)));
            if (touchingCount < touching.size() && !tipReleaseLogged) {
                SDL_LogInfo(SDL_LOG_CATEGORY_INPUT,
                            "Windows touchpad explicit Tip Switch release parsed: contacts=%u touching=%u scanTime=%u",
                            static_cast<unsigned int>(touching.size()),
                            static_cast<unsigned int>(touchingCount),
                            device.pendingHasScanTime ? device.pendingScanTime : 0);
                tipReleaseLogged = true;
            }

            inputHandler->handleWindowsTouchpadFrame(
                    reinterpret_cast<uint64_t>(device.handle),
                    pointerIds.data(), x.data(), y.data(), pressure.data(),
                    touching.data(),
                    static_cast<int>(pointerIds.size()));
            receivedInput = true;
            parsedFrameCount++;
            if (parsedFrameCount == 1 || parsedFrameCount % 600 == 0) {
                SDL_LogInfo(SDL_LOG_CATEGORY_INPUT,
                            "Windows touchpad HID frame parsed: frame=%llu contacts=%u scanTime=%u",
                            static_cast<unsigned long long>(parsedFrameCount),
                            static_cast<unsigned int>(pointerIds.size()),
                            device.pendingHasScanTime ? device.pendingScanTime : 0);
            }
            device.completedHasScanTime = device.pendingHasScanTime;
            device.completedScanTime = device.pendingScanTime;
            device.pendingContacts.clear();
            device.pendingContactCount = 0;
            device.pendingFrame = false;
            device.pendingHasScanTime = false;
        }
    }

    void handleRawInput(HRAWINPUT rawInputHandle)
    {
        UINT rawInputSize = 0;
        if (GetRawInputData(rawInputHandle, RID_INPUT, nullptr, &rawInputSize,
                            sizeof(RAWINPUTHEADER)) != 0 || rawInputSize == 0) {
            return;
        }

        std::vector<BYTE> rawInputData(rawInputSize);
        if (GetRawInputData(rawInputHandle, RID_INPUT, rawInputData.data(),
                            &rawInputSize, sizeof(RAWINPUTHEADER)) != rawInputSize) {
            return;
        }

        RAWINPUT* rawInput = reinterpret_cast<RAWINPUT*>(rawInputData.data());
        if (rawInput->header.dwType != RIM_TYPEHID ||
                rawInput->data.hid.dwSizeHid == 0 ||
                rawInput->data.hid.dwCount == 0) {
            return;
        }

        rawInputMessageCount++;
        if (rawInputMessageCount == 1) {
            SDL_LogInfo(SDL_LOG_CATEGORY_INPUT,
                        "Windows touchpad WM_INPUT received: device=%p reportBytes=%lu reportCount=%lu",
                        rawInput->header.hDevice,
                        rawInput->data.hid.dwSizeHid,
                        rawInput->data.hid.dwCount);
        }

        DeviceState* device = getDeviceState(rawInput->header.hDevice);
        if (!device) {
            if (!invalidDeviceLogged) {
                SDL_LogWarn(SDL_LOG_CATEGORY_INPUT,
                            "Windows touchpad WM_INPUT device could not be parsed: device=%p",
                            rawInput->header.hDevice);
                invalidDeviceLogged = true;
            }
            return;
        }

        const BYTE* report = rawInput->data.hid.bRawData;
        for (DWORD i = 0; i < rawInput->data.hid.dwCount; i++) {
            consumeReport(*device, report, rawInput->data.hid.dwSizeHid);
            report += rawInput->data.hid.dwSizeHid;
        }
    }

    SdlInputHandler* inputHandler;
    HWND hwnd;
    bool initialized;
    bool receivedInput;
    uint64_t rawInputMessageCount;
    uint64_t parsedFrameCount;
    bool invalidDeviceLogged;
    bool incompleteFrameLogged;
    bool zeroCountContinuationLogged;
    bool tipReleaseLogged;
    std::unordered_map<uintptr_t, std::unique_ptr<DeviceState>> devices;
};

WindowsTouchpadInput::WindowsTouchpadInput(SdlInputHandler* inputHandler)
    : m_Impl(std::make_unique<Impl>(inputHandler))
{
}

WindowsTouchpadInput::~WindowsTouchpadInput()
{
    shutdown();
}

bool WindowsTouchpadInput::initialize(SDL_Window* window)
{
    return m_Impl->initialize(window);
}

void WindowsTouchpadInput::shutdown()
{
    m_Impl->shutdown();
}

bool WindowsTouchpadInput::hasReceivedInput() const
{
    return m_Impl->hasReceivedInput();
}

void SDLCALL WindowsTouchpadInput::messageHook(void* userdata, void* hwnd,
                                               unsigned int message,
                                               Uint64 wParam, Sint64 lParam)
{
    static_cast<Impl*>(userdata)->handleMessage(hwnd, message, wParam, lParam);
}

#endif
