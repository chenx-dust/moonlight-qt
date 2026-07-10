#include <Limelight.h>
#include "SDL_compat.h"
#include "streaming/session.h"
#include "settings/mappingmanager.h"
#include "path.h"
#include "utils.h"

#ifdef Q_OS_WIN32
#include "wintouchpad.h"
#endif

#include <QtGlobal>
#include <QDir>
#include <QGuiApplication>
#include <QCoreApplication>

// Include SDL_syswm.h after Qt headers to avoid X11 macro conflicts on Linux
#include <SDL_syswm.h>

#ifdef Q_OS_WIN32
#include <Windows.h>
#include <Imm.h>
#pragma comment(lib, "imm32.lib")
#endif

SdlInputHandler::SdlInputHandler(StreamingPreferences& prefs, int streamWidth, int streamHeight)
    : m_Window(nullptr),
      m_MultiController(prefs.multiController),
      m_GamepadMouse(prefs.gamepadMouse),
      m_SwapMouseButtons(prefs.swapMouseButtons),
      m_SwapWinAltKeys(prefs.swapWinAltKeys),
      m_ReverseScrollDirection(prefs.reverseScrollDirection),
      m_SwapFaceButtons(prefs.swapFaceButtons),
      m_GamepadQuitCombo(prefs.gamepadQuitCombo),
      m_MouseWasInVideoRegion(false),
      m_PendingMouseButtonsAllUpOnVideoRegionLeave(false),
      m_PointerRegionLockActive(false),
      m_PointerRegionLockToggledByUser(false),
      m_FakeMouseCaptureActive(false),
      m_KeyboardCaptureActive(false),
      m_CaptureSystemKeysMode(prefs.captureSysKeysMode),
      m_MouseCursorCapturedVisibilityState(prefs.showLocalCursor ? SDL_ENABLE : SDL_DISABLE),
      m_LongPressTimer(0),
      m_StreamWidth(streamWidth),
      m_StreamHeight(streamHeight),
      m_AbsoluteMouseMode(prefs.absoluteMouseMode),
      m_AbsoluteTouchMode(prefs.absoluteTouchMode),
      m_DisabledTouchFeedback(false),
      m_NativeTouchpadEnabled(SDL_GetHintBoolean(SDL_HINT_TRACKPAD_IS_TOUCH_ONLY, SDL_FALSE) == SDL_TRUE),
      m_NativeTouchpadFallbackNotified(false),
      m_NativeTouchpadDeviceLogged(false),
      m_TouchpadFlushEventQueued(false),
      m_NativeTouchpadTransport(NTT_UNKNOWN),
      m_PendingTouchpadId(0),
      m_PendingTouchpadTimestamp(0),
      m_PendingTouchpadContactCount(0),
      m_ActiveTouchpadId(0),
      m_NextTouchpadPointerId(1),
      m_ActiveWindowsTouchpadDevice(0),
      m_LastWindowsTouchpadFrameTicks(0),
      m_WindowsTouchpadAbsoluteFallbackLogged(false),
      m_WindowsTouchpadMouseSuppressionLogged(false),
      m_WindowsTouchpadAlternateMouseIdLogged(false),
      m_LeftButtonReleaseTimer(0),
      m_RightButtonReleaseTimer(0),
      m_DragTimer(0),
      m_DragButton(0),
      m_NumFingersDown(0)
{
    // System keys are always captured when running without a DE
    if (!WMUtils::isRunningDesktopEnvironment()) {
        m_CaptureSystemKeysMode = StreamingPreferences::CSK_ALWAYS;
    }

    // Allow gamepad input when the app doesn't have focus if requested
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, prefs.backgroundGamepad ? "1" : "0");

#if !SDL_VERSION_ATLEAST(2, 0, 15)
    // For older versions of SDL (2.0.14 and earlier), use SDL_HINT_GRAB_KEYBOARD
    SDL_SetHintWithPriority(SDL_HINT_GRAB_KEYBOARD,
                            m_CaptureSystemKeysMode != StreamingPreferences::CSK_OFF ? "1" : "0",
                            SDL_HINT_OVERRIDE);
#endif

    // Opt-out of SDL's built-in Alt+Tab handling while keyboard grab is enabled
    SDL_SetHint(SDL_HINT_ALLOW_ALT_TAB_WHILE_GRABBED, "0");

    // Allow clicks to pass through to us when focusing the window. If we're in
    // absolute mouse mode, this will avoid the user having to click twice to
    // trigger a click on the host if the Moonlight window is not focused. In
    // relative mode, the click event will trigger the mouse to be recaptured.
    SDL_SetHint(SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH, "1");

    // Enabling extended input reports allows rumble to function on Bluetooth PS4/PS5
    // controllers, but breaks DirectInput applications. We will enable it because
    // it's likely that working rumble is what the user is expecting. If they don't
    // want this behavior, they can override it with the environment variable.
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS4_RUMBLE, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS5_RUMBLE, "1");

    // Populate special key combo configuration
    m_SpecialKeyCombos[KeyComboQuit].keyCombo = KeyComboQuit;
    m_SpecialKeyCombos[KeyComboQuit].keyCode = SDLK_q;
    m_SpecialKeyCombos[KeyComboQuit].scanCode = SDL_SCANCODE_Q;
    m_SpecialKeyCombos[KeyComboQuit].enabled = true;

    m_SpecialKeyCombos[KeyComboUngrabInput].keyCombo = KeyComboUngrabInput;
    m_SpecialKeyCombos[KeyComboUngrabInput].keyCode = SDLK_z;
    m_SpecialKeyCombos[KeyComboUngrabInput].scanCode = SDL_SCANCODE_Z;
    m_SpecialKeyCombos[KeyComboUngrabInput].enabled = WMUtils::isRunningDesktopEnvironment();

    m_SpecialKeyCombos[KeyComboToggleFullScreen].keyCombo = KeyComboToggleFullScreen;
    m_SpecialKeyCombos[KeyComboToggleFullScreen].keyCode = SDLK_x;
    m_SpecialKeyCombos[KeyComboToggleFullScreen].scanCode = SDL_SCANCODE_X;
    m_SpecialKeyCombos[KeyComboToggleFullScreen].enabled = WMUtils::isRunningDesktopEnvironment();

    m_SpecialKeyCombos[KeyComboToggleStatsOverlay].keyCombo = KeyComboToggleStatsOverlay;
    m_SpecialKeyCombos[KeyComboToggleStatsOverlay].keyCode = SDLK_s;
    m_SpecialKeyCombos[KeyComboToggleStatsOverlay].scanCode = SDL_SCANCODE_S;
    m_SpecialKeyCombos[KeyComboToggleStatsOverlay].enabled = true;

    m_SpecialKeyCombos[KeyComboToggleMouseMode].keyCombo = KeyComboToggleMouseMode;
    m_SpecialKeyCombos[KeyComboToggleMouseMode].keyCode = SDLK_m;
    m_SpecialKeyCombos[KeyComboToggleMouseMode].scanCode = SDL_SCANCODE_M;
    m_SpecialKeyCombos[KeyComboToggleMouseMode].enabled = true;

    m_SpecialKeyCombos[KeyComboToggleCursorHide].keyCombo = KeyComboToggleCursorHide;
    m_SpecialKeyCombos[KeyComboToggleCursorHide].keyCode = SDLK_c;
    m_SpecialKeyCombos[KeyComboToggleCursorHide].scanCode = SDL_SCANCODE_C;
    m_SpecialKeyCombos[KeyComboToggleCursorHide].enabled = true;

    m_SpecialKeyCombos[KeyComboToggleMinimize].keyCombo = KeyComboToggleMinimize;
    m_SpecialKeyCombos[KeyComboToggleMinimize].keyCode = SDLK_d;
    m_SpecialKeyCombos[KeyComboToggleMinimize].scanCode = SDL_SCANCODE_D;
    m_SpecialKeyCombos[KeyComboToggleMinimize].enabled = WMUtils::isRunningDesktopEnvironment();

    m_SpecialKeyCombos[KeyComboPasteText].keyCombo = KeyComboPasteText;
    m_SpecialKeyCombos[KeyComboPasteText].keyCode = SDLK_v;
    m_SpecialKeyCombos[KeyComboPasteText].scanCode = SDL_SCANCODE_V;
    m_SpecialKeyCombos[KeyComboPasteText].enabled = true;

    m_SpecialKeyCombos[KeyComboTogglePointerRegionLock].keyCombo = KeyComboTogglePointerRegionLock;
    m_SpecialKeyCombos[KeyComboTogglePointerRegionLock].keyCode = SDLK_l;
    m_SpecialKeyCombos[KeyComboTogglePointerRegionLock].scanCode = SDL_SCANCODE_L;
    m_SpecialKeyCombos[KeyComboTogglePointerRegionLock].enabled = true;

    m_SpecialKeyCombos[KeyComboQuitAndExit].keyCombo = KeyComboQuitAndExit;
    m_SpecialKeyCombos[KeyComboQuitAndExit].keyCode = SDLK_e;
    m_SpecialKeyCombos[KeyComboQuitAndExit].scanCode = SDL_SCANCODE_E;
    m_SpecialKeyCombos[KeyComboQuitAndExit].enabled = true;

    m_SpecialKeyCombos[KeyComboToggleKeyboardGrab].keyCombo = KeyComboToggleKeyboardGrab;
    m_SpecialKeyCombos[KeyComboToggleKeyboardGrab].keyCode = SDLK_k;
    m_SpecialKeyCombos[KeyComboToggleKeyboardGrab].scanCode = SDL_SCANCODE_K;
    m_SpecialKeyCombos[KeyComboToggleKeyboardGrab].enabled = WMUtils::isRunningDesktopEnvironment();

    m_OldIgnoreDevices = SDL_GetHint(SDL_HINT_GAMECONTROLLER_IGNORE_DEVICES);
    m_OldIgnoreDevicesExcept = SDL_GetHint(SDL_HINT_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT);

    QString streamIgnoreDevices = qgetenv("STREAM_GAMECONTROLLER_IGNORE_DEVICES");
    QString streamIgnoreDevicesExcept = qgetenv("STREAM_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT");

    if (!streamIgnoreDevices.isEmpty() && !streamIgnoreDevices.endsWith(',')) {
        streamIgnoreDevices += ',';
    }
    streamIgnoreDevices += m_OldIgnoreDevices;

    // STREAM_IGNORE_DEVICE_GUIDS allows to specify additional devices to be ignored when starting
    // the stream in case the scope of STREAM_GAMECONTROLLER_IGNORE_DEVICES is too broad. One such
    // case is "Steam Virtual Gamepad" where everything is under the same VID/PID, but different GUIDs.
    // Multiple GUIDs can be provided, but need to be separated by commas:
    //
    //     <GUID>,<GUID>,<GUID>,...
    //
    QString streamIgnoreDeviceGuids = qgetenv("STREAM_IGNORE_DEVICE_GUIDS");
#if QT_VERSION >= QT_VERSION_CHECK(5, 14, 0)
    m_IgnoreDeviceGuids = streamIgnoreDeviceGuids.split(',', Qt::SkipEmptyParts);
#else
    m_IgnoreDeviceGuids = streamIgnoreDeviceGuids.split(',', QString::SkipEmptyParts);
#endif

    // For SDL_HINT_GAMECONTROLLER_IGNORE_DEVICES, we use the union of SDL_GAMECONTROLLER_IGNORE_DEVICES
    // and STREAM_GAMECONTROLLER_IGNORE_DEVICES while streaming. STREAM_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT
    // overrides SDL_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT while streaming.
    SDL_SetHint(SDL_HINT_GAMECONTROLLER_IGNORE_DEVICES, streamIgnoreDevices.toUtf8());
    SDL_SetHint(SDL_HINT_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT, streamIgnoreDevicesExcept.toUtf8());

    // We must initialize joystick explicitly before gamecontroller in order
    // to ensure we receive gamecontroller attach events for gamepads where
    // SDL doesn't have a built-in mapping. By starting joystick first, we
    // can allow mapping manager to update the mappings before GC attach
    // events are generated.
    SDL_assert(!SDL_WasInit(SDL_INIT_JOYSTICK));
    if (SDL_InitSubSystem(SDL_INIT_JOYSTICK) != 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "SDL_InitSubSystem(SDL_INIT_JOYSTICK) failed: %s",
                     SDL_GetError());
    }

    MappingManager mappingManager;
    mappingManager.applyMappings();

    // Flush gamepad arrival and departure events which may be queued before
    // starting the gamecontroller subsystem again. This prevents us from
    // receiving duplicate arrival and departure events for the same gamepad.
    SDL_FlushEvent(SDL_CONTROLLERDEVICEADDED);
    SDL_FlushEvent(SDL_CONTROLLERDEVICEREMOVED);

    // We need to reinit this each time, since you only get
    // an initial set of gamepad arrival events once per init.
    SDL_assert(!SDL_WasInit(SDL_INIT_GAMECONTROLLER));
    if (SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER) != 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER) failed: %s",
                     SDL_GetError());
    }

#if !SDL_VERSION_ATLEAST(2, 0, 9)
    SDL_assert(!SDL_WasInit(SDL_INIT_HAPTIC));
    if (SDL_InitSubSystem(SDL_INIT_HAPTIC) != 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "SDL_InitSubSystem(SDL_INIT_HAPTIC) failed: %s",
                     SDL_GetError());
    }
#endif

    // Initialize the gamepad mask with currently attached gamepads to avoid
    // causing gamepads to unexpectedly disappear and reappear on the host
    // during stream startup as we detect currently attached gamepads one at a time.
    m_GamepadMask = getAttachedGamepadMask();

    SDL_zero(m_GamepadState);
    SDL_zero(m_LastTouchDownEvent);
    SDL_zero(m_LastTouchUpEvent);
    SDL_zero(m_TouchDownEvent);

    if (m_NativeTouchpadEnabled) {
        int touchDeviceCount = SDL_GetNumTouchDevices();
        const char* videoDriver = SDL_GetCurrentVideoDriver();
        SDL_LogInfo(SDL_LOG_CATEGORY_INPUT,
                    "Native touchpad device enumeration: videoDriver=%s touchDevices=%d",
                    videoDriver != nullptr ? videoDriver : "none",
                    touchDeviceCount);

        bool indirectAbsoluteFound = false;
        for (int i = 0; i < touchDeviceCount; i++) {
            SDL_TouchID touchId = SDL_GetTouchDevice(i);
            SDL_TouchDeviceType deviceType = SDL_GetTouchDeviceType(touchId);
            const char* deviceTypeName;
            switch (deviceType) {
            case SDL_TOUCH_DEVICE_DIRECT:
                deviceTypeName = "direct";
                break;
            case SDL_TOUCH_DEVICE_INDIRECT_ABSOLUTE:
                deviceTypeName = "indirect-absolute";
                indirectAbsoluteFound = true;
                break;
            case SDL_TOUCH_DEVICE_INDIRECT_RELATIVE:
                deviceTypeName = "indirect-relative";
                break;
            default:
                deviceTypeName = "invalid";
                break;
            }

#if SDL_VERSION_ATLEAST(2, 0, 22)
            const char* touchName = SDL_GetTouchName(i);
#else
            const char* touchName = nullptr;
#endif
            SDL_LogInfo(SDL_LOG_CATEGORY_INPUT,
                        "Native touchpad SDL device: index=%d touchId=%lld type=%s name=%s",
                        i,
                        static_cast<long long>(touchId),
                        deviceTypeName,
                        touchName != nullptr ? touchName : "unknown");
        }

        if (!indirectAbsoluteFound) {
#ifdef Q_OS_WIN32
            SDL_LogInfo(SDL_LOG_CATEGORY_INPUT,
                        "No indirect-absolute touchpad is exposed by SDL; trying Windows Raw Input");
#else
            SDL_LogWarn(SDL_LOG_CATEGORY_INPUT,
                        "No indirect-absolute touchpad is exposed by SDL; legacy pointer input remains active");
#endif
        }

#ifdef Q_OS_WIN32
        SDL_LogInfo(SDL_LOG_CATEGORY_INPUT,
                    "SDL 3.4.x does not expose Windows Precision Touchpads directly; Raw Input backend enabled");
#endif
    }
}

SdlInputHandler::~SdlInputHandler()
{
#ifdef Q_OS_WIN32
    m_WindowsTouchpadInput.reset();
#endif
    cancelNativeTouchpadContacts();

    for (int i = 0; i < MAX_GAMEPADS; i++) {
        if (m_GamepadState[i].mouseEmulationTimer != 0) {
            Session::get()->notifyMouseEmulationMode(false);
            SDL_RemoveTimer(m_GamepadState[i].mouseEmulationTimer);
        }
#if !SDL_VERSION_ATLEAST(2, 0, 9)
        if (m_GamepadState[i].haptic != nullptr) {
            SDL_HapticClose(m_GamepadState[i].haptic);
        }
#endif
        if (m_GamepadState[i].controller != nullptr) {
            SDL_GameControllerClose(m_GamepadState[i].controller);
        }
    }

    SDL_RemoveTimer(m_LongPressTimer);
    SDL_RemoveTimer(m_LeftButtonReleaseTimer);
    SDL_RemoveTimer(m_RightButtonReleaseTimer);
    SDL_RemoveTimer(m_DragTimer);

#if !SDL_VERSION_ATLEAST(2, 0, 9)
    SDL_QuitSubSystem(SDL_INIT_HAPTIC);
    SDL_assert(!SDL_WasInit(SDL_INIT_HAPTIC));
#endif

    SDL_QuitSubSystem(SDL_INIT_GAMECONTROLLER);
    SDL_assert(!SDL_WasInit(SDL_INIT_GAMECONTROLLER));

    SDL_QuitSubSystem(SDL_INIT_JOYSTICK);
    SDL_assert(!SDL_WasInit(SDL_INIT_JOYSTICK));

    // Return background event handling to off
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "0");

    // Restore the ignored devices
    SDL_SetHint(SDL_HINT_GAMECONTROLLER_IGNORE_DEVICES, m_OldIgnoreDevices.toUtf8());
    SDL_SetHint(SDL_HINT_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT, m_OldIgnoreDevicesExcept.toUtf8());

#ifdef STEAM_LINK
    // Hide SDL's cursor on Steam Link after quitting the stream.
    // FIXME: We should also do this for other situations where SDL
    // and Qt will draw their own mouse cursors like KMSDRM or RPi
    // video backends.
    SDL_ShowCursor(SDL_DISABLE);
#endif
}

void SdlInputHandler::setWindow(SDL_Window *window)
{
    m_Window = window;

#ifdef Q_OS_WIN32
    if (m_NativeTouchpadEnabled && !m_WindowsTouchpadInput) {
        auto windowsTouchpadInput = std::make_unique<WindowsTouchpadInput>(this);
        if (windowsTouchpadInput->initialize(window)) {
            m_WindowsTouchpadInput = std::move(windowsTouchpadInput);
        }
    }
#endif

#ifdef Q_OS_WIN32
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    if (SDL_GetWindowWMInfo(m_Window, &info) && info.subsystem == SDL_SYSWM_WINDOWS) {
        ImmAssociateContext(info.info.win.window, NULL);
    }
#endif
}

void SdlInputHandler::raiseAllKeys(bool clearKeys)
{
    if (m_KeysDown.isEmpty()) {
        return;
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Raising %d keys%s",
                (int)m_KeysDown.count(),
                clearKeys ? "" : " (keeping local state for retry)");

    int failedCount = 0;
    auto keysDown = m_KeysDown;

    for (auto keyDown : std::as_const(keysDown)) {
        SDL_LogDebug(SDL_LOG_CATEGORY_APPLICATION,
                     "Raising key: vk=0x%04x",
                     (int)keyDown);

        int rc = LiSendKeyboardEvent(keyDown, KEY_ACTION_UP, 0);
        if (rc == 0) {
            if (clearKeys) {
                m_KeysDown.remove(keyDown);
            }
        }
        else {
            failedCount++;
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "LiSendKeyboardEvent failed while raising key: rc=%d vk=0x%04x",
                        rc,
                        (int)keyDown);
        }
    }

    if (clearKeys && failedCount != 0) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Keeping %d keys marked down for a later retry",
                    failedCount);
    }
}

void SdlInputHandler::notifyMouseLeave()
{
    // SDL on Windows doesn't send the mouse button up until the mouse re-enters the window
    // after leaving it. This breaks some of the Aero snap gestures, so we'll capture it to
    // allow us to receive the mouse button up events later.
    //
    // On macOS and X11, capturing the mouse allows us to receive mouse motion outside the
    // window (button up already worked without capture).
    if (m_AbsoluteMouseMode && isCaptureActive()) {
        // NB: Not using SDL_GetGlobalMouseState() because we want our state not the system's
        Uint32 mouseState = SDL_GetMouseState(nullptr, nullptr);
        for (Uint32 button = SDL_BUTTON_LEFT; button <= SDL_BUTTON_X2; button++) {
            if (mouseState & SDL_BUTTON(button)) {
                SDL_CaptureMouse(SDL_TRUE);
                break;
            }
        }
    }
}

void SdlInputHandler::notifyFocusLost()
{
    Uint32 windowFlags = SDL_GetWindowFlags(m_Window);

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Input focus lost: windowFlags=0x%08x keysDown=%d capture=%d",
                (unsigned int)windowFlags,
                (int)m_KeysDown.count(),
                isCaptureActive() ? 1 : 0);

    cancelNativeTouchpadContacts();

    // Release mouse cursor when another window is activated (e.g. by using ALT+TAB).
    // This lets user to interact with our window's title bar and with the buttons in it.
    // Doing this while the window is full-screen breaks the transition out of FS
    // (desktop and exclusive), so we must check for that before releasing mouse capture.
    if (!(windowFlags & SDL_WINDOW_FULLSCREEN) && !m_AbsoluteMouseMode) {
        setCaptureActive(false);
    }

    // Raise all keys that are currently pressed. If we don't do this, certain keys
    // used in shortcuts that cause focus loss (such as Alt+Tab) may get stuck down.
    raiseAllKeys();
}

void SdlInputHandler::notifyFocusGained()
{
#ifdef Q_OS_WIN32
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    if (SDL_GetWindowWMInfo(m_Window, &info) && info.subsystem == SDL_SYSWM_WINDOWS) {
        ImmAssociateContext(info.info.win.window, NULL);
    }
#endif
}

bool SdlInputHandler::isCaptureActive()
{
    if (SDL_GetRelativeMouseMode()) {
        return true;
    }

    // Some platforms don't support SDL_SetRelativeMouseMode
    return m_FakeMouseCaptureActive;
}

void SdlInputHandler::updateKeyboardGrabState()
{
    bool shouldGrab = m_CaptureSystemKeysMode != StreamingPreferences::CSK_OFF && isCaptureActive();
    if (shouldGrab) {
        Uint32 windowFlags = SDL_GetWindowFlags(m_Window);
        if (m_CaptureSystemKeysMode == StreamingPreferences::CSK_FULLSCREEN &&
            !(windowFlags & SDL_WINDOW_FULLSCREEN)) {
            // Ungrab if it's fullscreen only and we left fullscreen
            shouldGrab = false;
        }
    }

    // Don't close the window on Alt+F4 when keyboard grab is enabled
    SDL_SetHint(SDL_HINT_WINDOWS_NO_CLOSE_ON_ALT_F4, shouldGrab ? "1" : "0");

#if SDL_VERSION_ATLEAST(2, 0, 15)
    // On SDL 2.0.15+, we can get keyboard-only grab on Win32, X11, and Wayland.
    // SDL 2.0.18 adds keyboard grab on macOS (if built with non-AppStore APIs).
    SDL_SetWindowKeyboardGrab(m_Window, shouldGrab ? SDL_TRUE : SDL_FALSE);
#endif

    m_KeyboardCaptureActive = shouldGrab;
}

bool SdlInputHandler::isSystemKeyCaptureActive()
{
    if (m_CaptureSystemKeysMode == StreamingPreferences::CSK_OFF) {
        return false;
    }

    if (m_Window == nullptr) {
        return false;
    }

    // NB: We used to check SDL_WINDOW_KEYBOARD_GRABBED here, but this isn't
    // always set when capture "fails" on SDL3, even though the user may have
    // configured the compositor to pass through system keys to us anyway.
    // See issues #1776 and #1900 for details.
    Uint32 windowFlags = SDL_GetWindowFlags(m_Window);
    if (!(windowFlags & SDL_WINDOW_INPUT_FOCUS) || !m_KeyboardCaptureActive) {
        return false;
    }

    if (m_CaptureSystemKeysMode == StreamingPreferences::CSK_FULLSCREEN &&
            !(windowFlags & SDL_WINDOW_FULLSCREEN)) {
        return false;
    }

    return true;
}

void SdlInputHandler::setCaptureActive(bool active)
{
    if (active) {
        // If we're in relative mode, try to activate SDL's relative mouse mode
        if (m_AbsoluteMouseMode || SDL_SetRelativeMouseMode(SDL_TRUE) < 0) {
            // Relative mouse mode didn't work or was disabled, so we'll just hide the cursor
            SDL_ShowCursor(m_MouseCursorCapturedVisibilityState);
            m_FakeMouseCaptureActive = true;
        }

        // Synchronize the client and host cursor when activating absolute capture
        if (m_AbsoluteMouseMode) {
            int mouseX, mouseY;
            int windowX, windowY;

            // We have to use SDL_GetGlobalMouseState() because macOS may not reflect
            // the new position of the mouse when outside the window.
            SDL_GetGlobalMouseState(&mouseX, &mouseY);

            // Convert global mouse state to window-relative
            SDL_GetWindowPosition(m_Window, &windowX, &windowY);
            mouseX -= windowX;
            mouseY -= windowY;

            if (isMouseInVideoRegion(mouseX, mouseY)) {
                // Synthesize a mouse event to synchronize the cursor
                SDL_MouseMotionEvent motionEvent = {};
                motionEvent.type = SDL_MOUSEMOTION;
                motionEvent.timestamp = SDL_GetTicks();
                motionEvent.windowID = SDL_GetWindowID(m_Window);
                motionEvent.x = mouseX;
                motionEvent.y = mouseY;
                handleMouseMotionEvent(&motionEvent);
            }
        }
    }
    else {
        // A capture transition can happen without a window focus event (for
        // example, when the user explicitly releases input). Ensure Sunshine
        // never retains contacts from the previous capture state.
        cancelNativeTouchpadContacts();

        if (m_FakeMouseCaptureActive) {
            // Display the cursor again
            SDL_ShowCursor(SDL_ENABLE);
            m_FakeMouseCaptureActive = false;
        }
        else {
            SDL_SetRelativeMouseMode(SDL_FALSE);
        }
    }

    // Update mouse pointer region constraints
    updatePointerRegionLock();

    // Now update the keyboard grab
    updateKeyboardGrabState();
}

void SdlInputHandler::handleTouchFingerEvent(SDL_TouchFingerEvent* event)
{
#if SDL_VERSION_ATLEAST(2, 0, 10)
    SDL_TouchDeviceType deviceType = SDL_GetTouchDeviceType(event->touchId);
    if (deviceType == SDL_TOUCH_DEVICE_INDIRECT_ABSOLUTE && m_NativeTouchpadEnabled) {
        handleNativeTouchpadEvent(event);
        return;
    }
    else if (deviceType == SDL_TOUCH_DEVICE_INDIRECT_RELATIVE && m_NativeTouchpadEnabled) {
        // Relative indirect devices don't provide physical surface coordinates,
        // so they cannot be represented by the native touchpad protocol.
        notifyNativeTouchpadFallback();
        handleRelativeFingerEvent(event);
        return;
    }
    else if (deviceType != SDL_TOUCH_DEVICE_DIRECT) {
        // With native touchpad input disabled, SDL leaves trackpads on the
        // traditional mouse path. Ignore any other indirect touch callbacks.
        return;
    }
#elif defined(Q_OS_DARWIN)
    // SDL2 sends touch events from trackpads by default on
    // macOS. This totally screws our actual mouse handling,
    // so we must explicitly ignore touch events on macOS
    // until SDL 2.0.10 where we have SDL_GetTouchDeviceType()
    // to tell them apart.
    return;
#endif

    if (m_AbsoluteTouchMode) {
        handleAbsoluteFingerEvent(event);
    }
    else {
        handleRelativeFingerEvent(event);
    }
}

uint32_t SdlInputHandler::getPointerId(SDL_FingerID fingerId)
{
    if ((uint64_t)fingerId > UINT32_MAX) {
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
        QByteArrayView bytes(reinterpret_cast<const char*>(&fingerId), sizeof(fingerId));
        return qChecksum(bytes);
#else
        return qChecksum(reinterpret_cast<const char*>(&fingerId), sizeof(fingerId));
#endif
    }

    return static_cast<uint32_t>(fingerId);
}

uint32_t SdlInputHandler::getTouchpadPointerId(SDL_FingerID fingerId)
{
    auto existingPointerId = m_TouchpadPointerIds.constFind(fingerId);
    if (existingPointerId != m_TouchpadPointerIds.cend()) {
        return existingPointerId.value();
    }

    // SDL finger IDs are signed 64-bit values, while the wire protocol uses
    // 32-bit IDs. Allocate collision-free IDs for the lifetime of each active
    // contact instead of truncating or reducing them to a short checksum.
    uint32_t pointerId;
    do {
        pointerId = m_NextTouchpadPointerId++;
        if (m_NextTouchpadPointerId == 0) {
            m_NextTouchpadPointerId = 1;
        }
    } while (pointerId == 0 || m_TouchpadPointerIds.values().contains(pointerId));

    m_TouchpadPointerIds.insert(fingerId, pointerId);
    return pointerId;
}

void SdlInputHandler::notifyNativeTouchpadFallback()
{
    if (m_NativeTouchpadFallbackNotified) {
        return;
    }

    m_NativeTouchpadFallbackNotified = true;
    SDL_LogWarn(SDL_LOG_CATEGORY_INPUT,
                "Native touchpad input is unavailable; using software pointer fallback");

    Session* session = Session::get();
    if (session != nullptr) {
        session->showStreamingToast(
                QCoreApplication::translate("SdlInputHandler",
                                            "Native touchpad input is unavailable. Using pointer fallback; disable high-precision touchpad input and restart Moonlight to restore full system gestures."),
                5000);
    }
}

void SdlInputHandler::selectNativeTouchpadTransport()
{
    if (m_NativeTouchpadTransport != NTT_UNKNOWN) {
        return;
    }

    uint32_t hostFeatures = LiGetHostFeatureFlags();
    if (hostFeatures & LI_FF_TOUCHPAD_FRAME_EVENTS) {
        m_NativeTouchpadTransport = NTT_FRAME;
        SDL_LogInfo(SDL_LOG_CATEGORY_INPUT,
                    "Native touchpad transport selected: frame (hostFeatures=0x%08x)",
                    hostFeatures);
    }
    else if (hostFeatures & LI_FF_TOUCHPAD_EVENTS) {
        m_NativeTouchpadTransport = NTT_INDIVIDUAL;
        SDL_LogInfo(SDL_LOG_CATEGORY_INPUT,
                    "Native touchpad transport selected: individual (hostFeatures=0x%08x)",
                    hostFeatures);
    }
    else {
        m_NativeTouchpadTransport = NTT_SOFTWARE_POINTER;
        SDL_LogInfo(SDL_LOG_CATEGORY_INPUT,
                    "Native touchpad transport selected: software-pointer (hostFeatures=0x%08x)",
                    hostFeatures);
    }
}

void SdlInputHandler::handleNativeTouchpadEvent(SDL_TouchFingerEvent* event)
{
    if (!m_NativeTouchpadDeviceLogged) {
        SDL_version runtimeVersion;
        SDL_GetVersion(&runtimeVersion);
        SDL_LogInfo(SDL_LOG_CATEGORY_INPUT,
                    "Native touchpad device detected: touchId=%lld type=indirect-absolute SDL=%u.%u.%u",
                    static_cast<long long>(event->touchId),
                    runtimeVersion.major, runtimeVersion.minor, runtimeVersion.patch);
        m_NativeTouchpadDeviceLogged = true;
    }

    selectNativeTouchpadTransport();

    if (m_NativeTouchpadTransport == NTT_SOFTWARE_POINTER) {
        notifyNativeTouchpadFallback();
        handleRelativeFingerEvent(event);
        return;
    }

    uint8_t eventType;
    switch (event->type) {
    case SDL_FINGERDOWN:
        eventType = LI_TOUCH_EVENT_DOWN;
        break;
    case SDL_FINGERMOTION:
        eventType = LI_TOUCH_EVENT_MOVE;
        break;
    case SDL_FINGERUP:
        eventType = LI_TOUCH_EVENT_UP;
        break;
    default:
        return;
    }

    if ((!m_ActiveTouchpadContacts.isEmpty() || !m_IgnoredTouchpadContacts.isEmpty()) &&
            event->touchId != m_ActiveTouchpadId) {
        // The wire protocol has no device identifier. Finish contacts from the
        // previous device before switching to another physical touchpad.
        cancelNativeTouchpadContacts();
    }
    m_ActiveTouchpadId = event->touchId;

    if (m_IgnoredTouchpadContacts.contains(event->fingerId)) {
        if (eventType == LI_TOUCH_EVENT_UP || eventType == LI_TOUCH_EVENT_CANCEL) {
            m_IgnoredTouchpadContacts.remove(event->fingerId);
            if (m_ActiveTouchpadContacts.isEmpty() && m_IgnoredTouchpadContacts.isEmpty()) {
                m_ActiveTouchpadId = 0;
            }
        }
        return;
    }

    bool contactIsActive = m_ActiveTouchpadContacts.contains(event->fingerId);
    if (eventType == LI_TOUCH_EVENT_DOWN && !contactIsActive &&
            m_ActiveTouchpadContacts.size() >= MAX_TOUCHPAD_FRAME_CONTACTS) {
        m_IgnoredTouchpadContacts.insert(event->fingerId);
        SDL_LogWarn(SDL_LOG_CATEGORY_INPUT,
                    "Native touchpad contact limit reached; ignoring fingerId=%lld",
                    static_cast<long long>(event->fingerId));
        return;
    }
    if (eventType != LI_TOUCH_EVENT_DOWN && !contactIsActive) {
        // Do not create an orphaned Move/Up pointer if its Down was not seen or
        // was deliberately ignored because the five-contact limit was reached.
        return;
    }

    if (m_PendingTouchpadContactCount > 0 &&
            (event->touchId != m_PendingTouchpadId ||
             event->timestamp != m_PendingTouchpadTimestamp)) {
        sendPendingTouchpadFrame();
    }
    if (m_PendingTouchpadContactCount == MAX_TOUCHPAD_FRAME_CONTACTS) {
        sendPendingTouchpadFrame();
    }

    if (m_PendingTouchpadContactCount == 0) {
        m_PendingTouchpadId = event->touchId;
        m_PendingTouchpadTimestamp = event->timestamp;
    }

    NativeTouchpadContact contact = {
        eventType,
        getTouchpadPointerId(event->fingerId),
        SDL_clamp(event->x, 0.0f, 1.0f),
        SDL_clamp(event->y, 0.0f, 1.0f),
        SDL_clamp(event->pressure, 0.0f, 1.0f),
    };
    m_PendingTouchpadContacts[m_PendingTouchpadContactCount++] = contact;

    if (eventType == LI_TOUCH_EVENT_UP || eventType == LI_TOUCH_EVENT_CANCEL) {
        m_ActiveTouchpadContacts.remove(event->fingerId);
        m_TouchpadPointerIds.remove(event->fingerId);
    }
    else {
        m_ActiveTouchpadContacts.insert(event->fingerId, contact);
    }
    if (m_ActiveTouchpadContacts.isEmpty() && m_IgnoredTouchpadContacts.isEmpty()) {
        m_ActiveTouchpadId = 0;
    }

    if (!m_TouchpadFlushEventQueued) {
        SDL_Event flushEvent = {};
        flushEvent.type = SDL_USEREVENT;
        flushEvent.user.code = SDL_CODE_FLUSH_TOUCHPAD_FRAME;
        flushEvent.user.data1 = this;
        if (SDL_PushEvent(&flushEvent) > 0) {
            m_TouchpadFlushEventQueued = true;
        }
        else {
            SDL_LogWarn(SDL_LOG_CATEGORY_INPUT,
                        "Unable to queue touchpad frame flush: %s",
                        SDL_GetError());
            sendPendingTouchpadFrame();
        }
    }
}

void SdlInputHandler::sendNativeTouchpadContacts(const NativeTouchpadContact* contacts, int contactCount,
                                                 uint16_t deviceWidthMm, uint16_t deviceHeightMm,
                                                 uint8_t buttonState, bool windowsSource)
{
    uint8_t eventTypes[MAX_TOUCHPAD_FRAME_CONTACTS];
    uint32_t pointerIds[MAX_TOUCHPAD_FRAME_CONTACTS];
    float x[MAX_TOUCHPAD_FRAME_CONTACTS];
    float y[MAX_TOUCHPAD_FRAME_CONTACTS];
    float pressure[MAX_TOUCHPAD_FRAME_CONTACTS];

    for (int i = 0; i < contactCount; i++) {
        eventTypes[i] = contacts[i].eventType;
        pointerIds[i] = contacts[i].pointerId;
        x[i] = contacts[i].x;
        y[i] = contacts[i].y;
        pressure[i] = contacts[i].pressure;
    }

    if (m_NativeTouchpadTransport == NTT_FRAME) {
        int rc = LiSendTouchpadFrameEvent(static_cast<uint8_t>(contactCount),
                                          eventTypes, pointerIds, x, y, pressure,
                                          LI_ROT_UNKNOWN, deviceWidthMm, deviceHeightMm,
                                          buttonState);
        if (rc == LI_ERR_UNSUPPORTED) {
            if (LiGetHostFeatureFlags() & LI_FF_TOUCHPAD_EVENTS) {
                m_NativeTouchpadTransport = NTT_INDIVIDUAL;
                SDL_LogWarn(SDL_LOG_CATEGORY_INPUT,
                            "Native touchpad transport downgraded: frame -> individual");
            }
            else {
                m_NativeTouchpadTransport = NTT_SOFTWARE_POINTER;
                SDL_LogWarn(SDL_LOG_CATEGORY_INPUT,
                            "Native touchpad transport downgraded: frame -> software-pointer");
                if (!windowsSource) {
                    transitionNativeTouchpadToSoftwarePointer();
                }
                notifyNativeTouchpadFallback();
                return;
            }
        }
        else {
            if (rc != 0) {
                SDL_LogWarn(SDL_LOG_CATEGORY_INPUT,
                            "LiSendTouchpadFrameEvent failed: %d",
                            rc);
            }
            return;
        }
    }

    if (m_NativeTouchpadTransport == NTT_INDIVIDUAL) {
        for (int i = 0; i < contactCount; i++) {
            int rc = LiSendTouchpadEvent(eventTypes[i], pointerIds[i],
                                         x[i], y[i], pressure[i],
                                         0.0f, 0.0f, LI_ROT_UNKNOWN,
                                         deviceWidthMm, deviceHeightMm, buttonState);
            if (rc == LI_ERR_UNSUPPORTED) {
                m_NativeTouchpadTransport = NTT_SOFTWARE_POINTER;
                SDL_LogWarn(SDL_LOG_CATEGORY_INPUT,
                            "Native touchpad transport downgraded: individual -> software-pointer");
                if (!windowsSource) {
                    transitionNativeTouchpadToSoftwarePointer();
                }
                notifyNativeTouchpadFallback();
                return;
            }
            else if (rc != 0) {
                SDL_LogWarn(SDL_LOG_CATEGORY_INPUT,
                            "LiSendTouchpadEvent failed: %d",
                            rc);
            }
        }
    }
}

void SdlInputHandler::handleWindowsTouchpadFrame(uint64_t deviceId,
                                                 const uint32_t* pointerIds,
                                                 const float* x, const float* y,
                                                 const float* pressure,
                                                 const uint8_t* touching,
                                                 int contactCount)
{
    if (m_AbsoluteMouseMode) {
        // Native touchpad packets move the host cursor independently from the
        // local Windows cursor. Resuming absolute mouse-position events after
        // a gesture would snap the host cursor back to the unrelated local
        // position. Keep the complete legacy pointer path in remote-desktop
        // mouse mode, where source-specific absolute mouse IDs are unavailable.
        if (!m_WindowsTouchpadAbsoluteFallbackLogged) {
            SDL_LogInfo(SDL_LOG_CATEGORY_INPUT,
                        "Windows native touchpad forwarding paused in absolute mouse mode; using legacy pointer input");
            m_WindowsTouchpadAbsoluteFallbackLogged = true;
        }
        cancelWindowsTouchpadContacts();
        return;
    }

    selectNativeTouchpadTransport();
    if (m_NativeTouchpadTransport == NTT_SOFTWARE_POINTER) {
        notifyNativeTouchpadFallback();
        return;
    }

    m_LastWindowsTouchpadFrameTicks = SDL_GetTicks();

    if (!m_ActiveWindowsTouchpadContacts.isEmpty() &&
            m_ActiveWindowsTouchpadDevice != deviceId) {
        cancelWindowsTouchpadContacts();
    }
    m_ActiveWindowsTouchpadDevice = deviceId;

    QHash<uint32_t, NativeTouchpadContact> currentContacts;
    QSet<uint32_t> endedContacts;
    NativeTouchpadContact changes[MAX_TOUCHPAD_FRAME_CONTACTS];
    int changeCount = 0;

    auto flushChanges = [&]() {
        if (changeCount > 0) {
            sendNativeTouchpadContacts(changes, changeCount, 0, 0, 0, true);
            changeCount = 0;
        }
    };

    for (int i = 0; i < contactCount && i < MAX_TOUCHPAD_FRAME_CONTACTS; i++) {
        if (!touching[i]) {
            auto previous = m_ActiveWindowsTouchpadContacts.constFind(pointerIds[i]);
            if (previous != m_ActiveWindowsTouchpadContacts.cend()) {
                NativeTouchpadContact release = previous.value();
                release.eventType = LI_TOUCH_EVENT_UP;
                changes[changeCount++] = release;
                endedContacts.insert(pointerIds[i]);
                if (changeCount == MAX_TOUCHPAD_FRAME_CONTACTS) {
                    flushChanges();
                }
            }
            continue;
        }

        const float contactX = SDL_clamp(x[i], 0.0f, 1.0f);
        const float contactY = SDL_clamp(y[i], 0.0f, 1.0f);
        const bool contactIsActive =
                m_ActiveWindowsTouchpadContacts.contains(pointerIds[i]);

        NativeTouchpadContact contact = {
            static_cast<uint8_t>(contactIsActive ?
                                 LI_TOUCH_EVENT_MOVE : LI_TOUCH_EVENT_DOWN),
            pointerIds[i],
            contactX,
            contactY,
            SDL_clamp(pressure[i], 0.0f, 1.0f),
        };
        currentContacts.insert(contact.pointerId, contact);
        changes[changeCount++] = contact;
        if (changeCount == MAX_TOUCHPAD_FRAME_CONTACTS) {
            flushChanges();
        }
    }

    for (auto it = m_ActiveWindowsTouchpadContacts.cbegin();
         it != m_ActiveWindowsTouchpadContacts.cend(); ++it) {
        if (currentContacts.contains(it.key()) || endedContacts.contains(it.key())) {
            continue;
        }

        NativeTouchpadContact contact = it.value();
        contact.eventType = LI_TOUCH_EVENT_UP;
        changes[changeCount++] = contact;
        if (changeCount == MAX_TOUCHPAD_FRAME_CONTACTS) {
            flushChanges();
        }
    }
    flushChanges();

    m_ActiveWindowsTouchpadContacts = currentContacts;
    if (currentContacts.isEmpty()) {
        m_ActiveWindowsTouchpadDevice = 0;
    }
}

void SdlInputHandler::cancelWindowsTouchpadContacts()
{
    NativeTouchpadContact contacts[MAX_TOUCHPAD_FRAME_CONTACTS];
    int contactCount = 0;
    for (auto it = m_ActiveWindowsTouchpadContacts.cbegin();
         it != m_ActiveWindowsTouchpadContacts.cend(); ++it) {
        NativeTouchpadContact contact = it.value();
        contact.eventType = LI_TOUCH_EVENT_CANCEL;
        contacts[contactCount++] = contact;
    }
    if (contactCount > 0) {
        sendNativeTouchpadContacts(contacts, contactCount, 0, 0, 0, true);
    }

    m_ActiveWindowsTouchpadContacts.clear();
    m_ActiveWindowsTouchpadDevice = 0;
}

bool SdlInputHandler::shouldSuppressWindowsTouchpadMouseEvent(Uint32 mouseId)
{
#ifdef Q_OS_WIN32
    if (!m_WindowsTouchpadInput || !m_WindowsTouchpadInput->hasReceivedInput() ||
            m_NativeTouchpadTransport == NTT_UNKNOWN ||
            m_NativeTouchpadTransport == NTT_SOFTWARE_POINTER) {
        return false;
    }

    if (m_AbsoluteMouseMode) {
        return false;
    }

    // SDL3 assigns its global mouse device ID 1 to legacy Windows mouse
    // messages. sdl2-compat preserves that ID in the SDL2 event ABI. Precision
    // Touchpad promoted mouse events arrive through this global device, while
    // physical Raw Input mice retain their distinct IDs. Some SDL versions use
    // zero for the same null-device path, so handle both representations.
    constexpr Uint32 SDL3_GLOBAL_MOUSE_ID = 1;
    constexpr Uint32 PROMOTED_MOUSE_GRACE_PERIOD_MS = 100;
    const Uint32 frameAge = m_LastWindowsTouchpadFrameTicks == 0 ? UINT32_MAX :
            SDL_GetTicks() - m_LastWindowsTouchpadFrameTicks;
    const bool touchpadFrameWindow = !m_ActiveWindowsTouchpadContacts.isEmpty() ||
            frameAge <= PROMOTED_MOUSE_GRACE_PERIOD_MS;
    const bool suppress = mouseId == 0 || mouseId == SDL3_GLOBAL_MOUSE_ID ||
            touchpadFrameWindow;
    if (suppress && !m_WindowsTouchpadMouseSuppressionLogged) {
        SDL_LogInfo(SDL_LOG_CATEGORY_INPUT,
                    "Suppressing Windows touchpad-promoted SDL mouse events: mouseId=%u active=%d frameAge=%u",
                    static_cast<unsigned int>(mouseId),
                    m_ActiveWindowsTouchpadContacts.isEmpty() ? 0 : 1,
                    static_cast<unsigned int>(frameAge));
        m_WindowsTouchpadMouseSuppressionLogged = true;
    }
    if (suppress && mouseId > SDL3_GLOBAL_MOUSE_ID && touchpadFrameWindow &&
            !m_WindowsTouchpadAlternateMouseIdLogged) {
        SDL_LogInfo(SDL_LOG_CATEGORY_INPUT,
                    "Windows touchpad promoted events use an alternate SDL mouse ID: mouseId=%u",
                    static_cast<unsigned int>(mouseId));
        m_WindowsTouchpadAlternateMouseIdLogged = true;
    }
    return suppress;
#else
    Q_UNUSED(mouseId);
    return false;
#endif
}

void SdlInputHandler::transitionNativeTouchpadToSoftwarePointer()
{
    // The relative touch handler cannot process Move/Up events until it has a
    // matching Down. Seed up to the two contacts supported by the legacy
    // software pointer path, suppressing tap/drag recognition for this partial
    // gesture because its original Down was sent through the native protocol.
    SDL_zero(m_TouchDownEvent);
    int relativeFingerCount = 0;

    for (int i = 0; i < SDL_GetNumTouchFingers(m_ActiveTouchpadId) &&
                    relativeFingerCount < MAX_FINGERS; i++) {
        SDL_Finger* finger = SDL_GetTouchFinger(m_ActiveTouchpadId, i);
        if (finger == nullptr || !m_ActiveTouchpadContacts.contains(finger->id)) {
            continue;
        }

        const NativeTouchpadContact& contact = m_ActiveTouchpadContacts[finger->id];
        SDL_TouchFingerEvent& downEvent = m_TouchDownEvent[relativeFingerCount++];
        downEvent.type = SDL_FINGERDOWN;
        downEvent.touchId = m_ActiveTouchpadId;
        downEvent.fingerId = finger->id;
        downEvent.timestamp = 0;
        downEvent.x = contact.x;
        downEvent.y = contact.y;
        downEvent.pressure = contact.pressure;
    }

    m_NumFingersDown = relativeFingerCount;
}

void SdlInputHandler::sendPendingTouchpadFrame()
{
    if (m_PendingTouchpadContactCount == 0) {
        return;
    }

    sendNativeTouchpadContacts(m_PendingTouchpadContacts,
                               m_PendingTouchpadContactCount);
    m_PendingTouchpadContactCount = 0;
    m_PendingTouchpadId = 0;
    m_PendingTouchpadTimestamp = 0;
}

void SdlInputHandler::flushPendingTouchpadFrameEvent()
{
    m_TouchpadFlushEventQueued = false;
    sendPendingTouchpadFrame();
}

void SdlInputHandler::cancelNativeTouchpadContacts()
{
    sendPendingTouchpadFrame();

    NativeTouchpadContact contacts[MAX_TOUCHPAD_FRAME_CONTACTS];
    int contactCount = 0;
    for (auto it = m_ActiveTouchpadContacts.cbegin();
         it != m_ActiveTouchpadContacts.cend(); ++it) {
        NativeTouchpadContact contact = it.value();
        contact.eventType = LI_TOUCH_EVENT_CANCEL;
        contacts[contactCount++] = contact;

        if (contactCount == MAX_TOUCHPAD_FRAME_CONTACTS) {
            sendNativeTouchpadContacts(contacts, contactCount);
            contactCount = 0;
        }
    }
    if (contactCount > 0) {
        sendNativeTouchpadContacts(contacts, contactCount);
    }

    m_ActiveTouchpadContacts.clear();
    m_TouchpadPointerIds.clear();
    m_IgnoredTouchpadContacts.clear();
    m_ActiveTouchpadId = 0;
    cancelWindowsTouchpadContacts();
}
