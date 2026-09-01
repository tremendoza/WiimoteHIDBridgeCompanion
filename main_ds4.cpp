/*
Filename: main.cpp
Abstract: Companion Application - Dedicated Debug Monitor HUD with Strict Test Mode & Audio Chime.
          Observes Wiimote HID Bridge devices, displays formatted telemetry,
          and maps motion/input data to ViGEm virtual DS4 gamepads and FakerInput absolute mice.
          Supports 'testmode' CLI argument for strict telemetry console logging, A+B rumble, and Home button audio chime.
*/

#define NOMINMAX
#include <windows.h>
#include <setupapi.h>
#include <initguid.h>
#include <devguid.h>
#include <hidsdi.h>
#include <iostream>
#include <iomanip>
#include <cfgmgr32.h>
#include <algorithm>
#include <cmath>
#include <atomic>
#include <thread>
#include <vector>
#include <string>
#include <memory>
#include <unordered_map>
#include <optional>
#include <mutex>
#include <tlhelp32.h>

// --- ViGEm Configuration Headers ---
#include "ViGEm\Client.h"

// Bluetooth APIs
#include <BluetoothAPIs.h>

#include "..\WiimoteHIDBridge\Shared.h"
#include "..\WiimoteHIDBridge\WiimoteData.h"

#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "hid.lib")
#pragma comment(lib, "cfgmgr32.lib")
#pragma comment(lib, "Bthprops.lib")
#pragma comment(lib, "vigemclient.lib")

// Standard HID Class Interface GUID: {4D1E55B2-F16F-11CF-88CB-001111000030}
static const GUID GUID_DEVINTERFACE_HID = {
    0x4D1E55B2, 0xF16F, 0x11CF, { 0x88, 0xCB, 0x00, 0x11, 0x11, 0x00, 0x00, 0x30 }
};

#define FAKERINPUT_VID 0xFE0F
#define FAKERINPUT_PID 0x00FF

#define REPORTID_CONTROL                0x40
#define REPORTID_ABSOLUTE_MOUSE         0x04
#define REPORTID_CHECK_API_VERSION      0x41
#define CONTROL_REPORT_SIZE             0x41
#define FAKERINPUT_MIN_API_VERSION      0x01

#pragma pack(push, 1)
struct FakerInputControlReportHeader {
    BYTE ReportID;
    BYTE ReportLength;
};

struct FakerInputAbsMouseReport {
    BYTE   ReportID;
    BYTE   Button;
    USHORT XValue;
    USHORT YValue;
    BYTE   WheelPosition;
};

struct FakerInputAPIVersionReport {
    BYTE   ReportID;
    UINT32 ApiVersion;
};
#pragma pack(pop)

// Global ViGEm Client Handle
static PVIGEM_CLIENT g_vigem = nullptr;

// --- Standard DS4 Gamepad Button Bitmasks ---
namespace DS4Btn {
    constexpr std::uint16_t Square = 1 << 4;
    constexpr std::uint16_t Cross = 1 << 5;
    constexpr std::uint16_t Circle = 1 << 6;
    constexpr std::uint16_t Triangle = 1 << 7;
    constexpr std::uint16_t L1 = 1 << 8;
    constexpr std::uint16_t R1 = 1 << 9;
    constexpr std::uint16_t L2 = 1 << 10;
    constexpr std::uint16_t R2 = 1 << 11;
    constexpr std::uint16_t Share = 1 << 12;
    constexpr std::uint16_t Options = 1 << 13;
    constexpr std::uint16_t L3 = 1 << 14;
    constexpr std::uint16_t R3 = 1 << 15;

    // DPad mapping fits into the lower 4 bits of wButtons
    constexpr std::uint16_t DPad_North = 0;
    constexpr std::uint16_t DPad_NorthEast = 1;
    constexpr std::uint16_t DPad_East = 2;
    constexpr std::uint16_t DPad_SouthEast = 3;
    constexpr std::uint16_t DPad_South = 4;
    constexpr std::uint16_t DPad_SouthWest = 5;
    constexpr std::uint16_t DPad_West = 6;
    constexpr std::uint16_t DPad_NorthWest = 7;
    constexpr std::uint16_t DPad_None = 8;

    // Special Buttons mapping
    constexpr std::uint8_t Special_PS = 1 << 0;
    constexpr std::uint8_t Special_Touchpad = 1 << 1;
}

static std::atomic<int> g_screenW{ 1920 };
static std::atomic<int> g_screenH{ 1080 };

// Global CLI Override Flags
bool g_cmd_mode_specified = false;
bool g_irmouse_cmd = false;
bool g_irxy_cmd = false;
bool g_irmousegamepad_cmd = false;
bool g_testmode = false;
std::string g_sensor_bar_pos_cmd = "";
bool g_invert_ir_x_cmd = false;
bool g_invert_ir_y_cmd = false;

static void UpdateScreenResolution() {
    int w = GetSystemMetrics(SM_CXSCREEN);
    int h = GetSystemMetrics(SM_CYSCREEN);
    if (w > 0 && h > 0) {
        g_screenW.store(w);
        g_screenH.store(h);
    }
}

static LRESULT CALLBACK DisplayChangeWndProc(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam) {
    if (uMsg == WM_DISPLAYCHANGE || uMsg == 0x007E) {
        int newW = (int)LOWORD(lParam);
        int newH = (int)HIWORD(lParam);
        if (newW <= 0 || newH <= 0) {
            newW = GetSystemMetrics(SM_CXSCREEN);
            newH = GetSystemMetrics(SM_CYSCREEN);
        }
        if (newW > 0 && newH > 0) {
            g_screenW.store(newW);
            g_screenH.store(newH);
        }
        return 0;
    }
    if (uMsg == WM_SETTINGCHANGE || uMsg == WM_DPICHANGED) {
        UpdateScreenResolution();
        return 0;
    }
    return DefWindowProcA(hwnd, uMsg, wParam, lParam);
}

static void StartDisplayChangeMonitorThread() {
    HMODULE hUser32 = GetModuleHandleA("user32.dll");
    if (hUser32) {
        typedef BOOL(WINAPI* PFN_SetProcessDpiAwarenessContext)(HANDLE);
        PFN_SetProcessDpiAwarenessContext pSetDpi = (PFN_SetProcessDpiAwarenessContext)GetProcAddress(hUser32, "SetProcessDpiAwarenessContext");
        if (pSetDpi) {
            pSetDpi((HANDLE)-4); // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2
        }
        else {
            typedef BOOL(WINAPI* PFN_SetProcessDPIAware)();
            PFN_SetProcessDPIAware pSetDpiOld = (PFN_SetProcessDPIAware)GetProcAddress(hUser32, "SetProcessDPIAware");
            if (pSetDpiOld) pSetDpiOld();
        }
    }

    UpdateScreenResolution();

    std::thread([]() {
        WNDCLASSA wc = { 0 };
        wc.lpfnWndProc = DisplayChangeWndProc;
        wc.hInstance = GetModuleHandleA(NULL);
        wc.lpszClassName = "WiimoteDisplayChangeMonitor";
        RegisterClassA(&wc);

        HWND hwnd = CreateWindowExA(0, "WiimoteDisplayChangeMonitor", "WiimoteDisplayChangeMonitorWindow",
            WS_OVERLAPPED, 0, 0, 0, 0, NULL, NULL, GetModuleHandleA(NULL), NULL);

        MSG msg;
        while (GetMessageA(&msg, NULL, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
        }).detach();
}

static bool SendFakerInputAbsoluteMouse(HANDLE hDevice, USHORT x, USHORT y, BYTE buttons = 0, BYTE wheel = 0) {
    if (hDevice == INVALID_HANDLE_VALUE || !hDevice) return false;
    BYTE reportBuffer[CONTROL_REPORT_SIZE] = { 0 };

    auto* header = reinterpret_cast<FakerInputControlReportHeader*>(reportBuffer);
    header->ReportID = REPORTID_CONTROL;
    header->ReportLength = sizeof(FakerInputAbsMouseReport);

    auto* mouseReport = reinterpret_cast<FakerInputAbsMouseReport*>(&reportBuffer[sizeof(FakerInputControlReportHeader)]);
    mouseReport->ReportID = REPORTID_ABSOLUTE_MOUSE;
    mouseReport->Button = buttons;
    mouseReport->XValue = x;
    mouseReport->YValue = y;
    mouseReport->WheelPosition = wheel;

    DWORD bytesWritten = 0;
    return WriteFile(hDevice, reportBuffer, CONTROL_REPORT_SIZE, &bytesWritten, nullptr) != FALSE;
}

static HANDLE AcquireFakerInputHandle(int playerIndex) {
    HDEVINFO deviceInfoSet = SetupDiGetClassDevs(&GUID_DEVINTERFACE_HID, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (deviceInfoSet == INVALID_HANDLE_VALUE) return INVALID_HANDLE_VALUE;

    SP_DEVICE_INTERFACE_DATA interfaceData = {};
    interfaceData.cbSize = sizeof(SP_DEVICE_INTERFACE_DATA);
    DWORD index = 0;
    int foundCount = 0;
    HANDLE resultHandle = INVALID_HANDLE_VALUE;

    while (SetupDiEnumDeviceInterfaces(deviceInfoSet, nullptr, &GUID_DEVINTERFACE_HID, index++, &interfaceData)) {
        DWORD requiredSize = 0;
        SetupDiGetDeviceInterfaceDetailW(deviceInfoSet, &interfaceData, nullptr, 0, &requiredSize, nullptr);

        std::vector<BYTE> detailBuffer(requiredSize);
        auto* detailData = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(detailBuffer.data());
        detailData->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);

        if (!SetupDiGetDeviceInterfaceDetailW(deviceInfoSet, &interfaceData, detailData, requiredSize, nullptr, nullptr)) {
            continue;
        }

        HANDLE hTest = CreateFileW(detailData->DevicePath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hTest == INVALID_HANDLE_VALUE) {
            hTest = CreateFileW(detailData->DevicePath, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        }
        if (hTest == INVALID_HANDLE_VALUE) continue;

        HIDD_ATTRIBUTES attrib = {};
        attrib.Size = sizeof(HIDD_ATTRIBUTES);
        if (HidD_GetAttributes(hTest, &attrib)) {
            if (attrib.VendorID == FAKERINPUT_VID && attrib.ProductID == FAKERINPUT_PID) {
                BYTE testBuffer[CONTROL_REPORT_SIZE] = { 0 };
                auto* header = reinterpret_cast<FakerInputControlReportHeader*>(testBuffer);
                header->ReportID = REPORTID_CONTROL;
                header->ReportLength = sizeof(FakerInputAPIVersionReport);

                auto* verReport = reinterpret_cast<FakerInputAPIVersionReport*>(&testBuffer[sizeof(FakerInputControlReportHeader)]);
                verReport->ReportID = REPORTID_CHECK_API_VERSION;
                verReport->ApiVersion = FAKERINPUT_MIN_API_VERSION;

                DWORD bytesWritten = 0;
                if (WriteFile(hTest, testBuffer, CONTROL_REPORT_SIZE, &bytesWritten, nullptr)) {
                    if (foundCount == playerIndex) {
                        resultHandle = hTest;
                        break;
                    }
                    foundCount++;
                }
            }
        }
        CloseHandle(hTest);
    }
    SetupDiDestroyDeviceInfoList(deviceInfoSet);
    return resultHandle;
}

struct WiimoteNode {
    std::wstring devicePath;
    std::string hardware_id;
    std::string instance_id;
    HANDLE devHandle = INVALID_HANDLE_VALUE;

    // --- Virtual Device Fields ---
    PVIGEM_TARGET ds4_target = nullptr;
    HANDLE fakerHandle = INVALID_HANDLE_VALUE;

    std::atomic<bool> game_wants_rumble{ false };
    std::atomic<ULONGLONG> last_rumble_update_time{ 0 };

    std::atomic<bool> is_active{ false };
    std::atomic<bool> is_streaming{ false };
    std::atomic<uint64_t> reports_received{ 0 };
    std::atomic<int> player_index{ -1 };
    std::thread worker;

    // Edge detection tracking for Home button audio chime
    bool last_home_pressed = false;

    // Per-controller calibration offsets loaded from calibration.ini
    float yaw_offset = 0.0f;
    float pitch_offset = 0.0f;
    float roll_offset = 0.0f;
    float gyro_sensitivity = 1.0f;
    float gyro_deadzone = 1.0f;

    // Mutually Exclusive IR Mode Flags
    bool irmouse = false;
    bool irxy = false;
    bool irmousegamepad = false;

    bool sensor_bar_is_top = true;
    bool invert_ir_x = false;
    bool invert_ir_y = false;

    // Telemetry snapshot for monitor HUD
    InputReport37 lastReport{};
    float last_speed_yaw = 0.0f;
    float last_speed_pitch = 0.0f;
    float last_speed_roll = 0.0f;
    bool has_nunchuk = false;

    // Wiimote Accel telemetry snapshot
    std::atomic<uint16_t> last_wm_acc_x{ 512 };
    std::atomic<uint16_t> last_wm_acc_y{ 512 };
    std::atomic<uint16_t> last_wm_acc_z{ 512 };

    // Nunchuk telemetry snapshot
    std::atomic<uint8_t> last_nun_x{ 128 };
    std::atomic<uint8_t> last_nun_y{ 128 };
    std::atomic<uint16_t> last_nun_acc_x{ 512 };
    std::atomic<uint16_t> last_nun_acc_y{ 512 };
    std::atomic<uint16_t> last_nun_acc_z{ 512 };
    std::atomic<bool> last_nun_c{ false };
    std::atomic<bool> last_nun_z{ false };

    // --- Robust 2D Spatial IR Tracking & Rotation Compensation State ---
    bool ir_calibrated = false;
    int offset_x1 = -35;
    int offset_y1 = 0;
    int offset_x2 = 35;
    int offset_y2 = 0;
    int last_x1 = 480;
    int last_y1 = 384;
    int last_x2 = 540;
    int last_y2 = 384;
    int last_center_x = 512;
    int last_center_y = 384;
    int stored_half_w = 35;
    int stored_half_h = 0;
    bool has_valid_dots = false;
    bool last_d1_valid = false;
    bool last_d2_valid = false;
    float last_roll_angle_deg = 0.0f;
    float smoothed_acc_x = 512.0f;
    float smoothed_acc_y = 512.0f;

    USHORT last_abs_x = 16383;
    USHORT last_abs_y = 16383;
    BYTE last_mouse_buttons = 0;

    // Throttles attachment retries
    ULONGLONG last_attach_attempt_time = 0;

    static VOID CALLBACK ViGEmDS4Notification(
        PVIGEM_CLIENT Client,
        PVIGEM_TARGET Target,
        UCHAR LargeMotor,
        UCHAR SmallMotor,
        DS4_LIGHTBAR_COLOR LightbarColor,
        LPVOID UserData
    ) {
        WiimoteNode* node = reinterpret_cast<WiimoteNode*>(UserData);
        if (node) {
            bool useRumble = false;
            bool useLight = false;

            // 1. If we receive > 0, it's definitely a valid Rumble packet.
            if (LargeMotor != 0 || SmallMotor != 0) {
                useRumble = true;
            }

            // 2. If Lightbar is non-zero, it might just be a lightbar update. 
            // DS4Windows ignores '0' motor values if the lightbar is active to prevent premature dropouts.
            if (LightbarColor.Red != 0 || LightbarColor.Green != 0 || LightbarColor.Blue != 0) {
                useLight = true;
            }

            // 3. Fallback: If motor is 0 AND lightbar is 0, it could be a legitimate Stop command.
            // If we are currently rumbling, accept this as a command to stop.
            if (!useRumble && !useLight) {
                if (node->game_wants_rumble.load()) {
                    useRumble = true;
                }
            }

            // 4. Finally apply the validated rumble decision
            if (useRumble) {
                bool is_now_rumbling = (LargeMotor > 0 || SmallMotor > 0);
                node->game_wants_rumble = is_now_rumbling;
                if (is_now_rumbling) {
                    // Update timestamp so the Autostop Watchdog knows we're still actively commanded
                    node->last_rumble_update_time = GetTickCount64();
                }
            }
        }
    }

    ~WiimoteNode() {
        RemoveOutputDevices();
    }

    void RemoveOutputDevices() {
        if (ds4_target) {
            if (g_vigem) {
                vigem_target_ds4_unregister_notification(ds4_target);
                vigem_target_remove(g_vigem, ds4_target);
            }
            vigem_target_free(ds4_target);
            ds4_target = nullptr;
        }
        if (fakerHandle != INVALID_HANDLE_VALUE) {
            CloseHandle(fakerHandle);
            fakerHandle = INVALID_HANDLE_VALUE;
        }
    }

    void EnsureOutputDevices() {
        if (g_testmode) return;

        bool needMouse = (irmouse || irmousegamepad);
        bool needGamepad = (!irmouse);

        ULONGLONG now = GetTickCount64();
        if ((now - last_attach_attempt_time) < 2000) {
            return;
        }
        last_attach_attempt_time = now;

        if (needGamepad) {
            if (!ds4_target && g_vigem) {
                ds4_target = vigem_target_ds4_alloc();
                VIGEM_ERROR err = vigem_target_add(g_vigem, ds4_target);
                if (VIGEM_SUCCESS(err)) {
                    vigem_target_ds4_register_notification(g_vigem, ds4_target, ViGEmDS4Notification, this);
                }
                else {
                    vigem_target_free(ds4_target);
                    ds4_target = nullptr;
                }
            }
        }
        else if (ds4_target) {
            if (g_vigem) {
                vigem_target_ds4_unregister_notification(ds4_target);
                vigem_target_remove(g_vigem, ds4_target);
            }
            vigem_target_free(ds4_target);
            ds4_target = nullptr;
        }

        if (needMouse) {
            if (fakerHandle == INVALID_HANDLE_VALUE) {
                fakerHandle = AcquireFakerInputHandle(player_index.load());
            }
        }
        else if (fakerHandle != INVALID_HANDLE_VALUE) {
            CloseHandle(fakerHandle);
            fakerHandle = INVALID_HANDLE_VALUE;
        }
    }
};

static SHORT ScaleAxis(uint8_t val) {
    int centered = static_cast<int>(val) - 128;
    if (std::abs(centered) < 10) return 0;
    int scaled = centered * 256;
    return static_cast<SHORT>(std::max(-32768, std::min(scaled, 32767)));
}

static SHORT ScaleGyro(float degreesPerSecond, float sensitivity, float deadzone) {
    float sensitivityMultiplier = std::max(1.0f, std::min(sensitivity, 10.0f));
    float deadzoneMultiplier = std::max(1.0f, std::min(deadzone, 10.0f));
    float finalDeadzone = deadzoneMultiplier * 0.5f;
    if (std::abs(degreesPerSecond) < finalDeadzone) return 0;
    float baseSensitivity = 32767.0f / 150.0f;
    int scaled = static_cast<int>(degreesPerSecond * baseSensitivity * sensitivityMultiplier);
    return static_cast<SHORT>(std::max(-32768, std::min(scaled, 32767)));
}

std::string ToUpper(const std::string& str) {
    std::string result = str;
    for (char& c : result) c = static_cast<char>(toupper(c));
    return result;
}

void EnsureCalibrationFileExists(const std::string& iniPath) {
    DWORD dwAttrib = GetFileAttributesA(iniPath.c_str());
    if (dwAttrib == INVALID_FILE_ATTRIBUTES) {
        WritePrivateProfileStringA("Global", "irxy", "0", iniPath.c_str());
        WritePrivateProfileStringA("Global", "irmouse", "0", iniPath.c_str());
        WritePrivateProfileStringA("Global", "irmousegamepad", "0", iniPath.c_str());
        WritePrivateProfileStringA("Global", "sensor_bar_position", "top", iniPath.c_str());
        WritePrivateProfileStringA("Global", "invert_irx", "0", iniPath.c_str());
        WritePrivateProfileStringA("Global", "invert_iry", "0", iniPath.c_str());
    }
}

void LoadCalibration(WiimoteNode* node, const std::string& iniPath) {
    if (!node) return;
    char valBuf[64] = { 0 };

    std::vector<std::string> sectionsToTry;
    if (!node->hardware_id.empty()) {
        sectionsToTry.push_back(node->hardware_id);
    }
    if (!node->instance_id.empty()) {
        sectionsToTry.push_back(node->instance_id);
    }
    sectionsToTry.push_back("Player" + std::to_string(node->player_index.load() + 1));
    sectionsToTry.push_back("Global");

    if (g_cmd_mode_specified) {
        node->irmouse = g_irmouse_cmd;
        node->irxy = g_irxy_cmd;
        node->irmousegamepad = g_irmousegamepad_cmd;
    }
    else {
        node->irmouse = false;
        node->irxy = false;
        node->irmousegamepad = false;
        bool found_mode = false;

        for (const auto& sec : sectionsToTry) {
            if (sec.empty()) continue;
            GetPrivateProfileStringA(sec.c_str(), "irmouse", "__NOTSET__", valBuf, sizeof(valBuf), iniPath.c_str());
            if (std::string(valBuf) != "__NOTSET__") {
                std::string val = ToUpper(valBuf);
                if (val == "1" || val == "TRUE" || val == "ON") node->irmouse = true;
            }
            GetPrivateProfileStringA(sec.c_str(), "irxy", "__NOTSET__", valBuf, sizeof(valBuf), iniPath.c_str());
            if (std::string(valBuf) != "__NOTSET__") {
                std::string val = ToUpper(valBuf);
                if (val == "1" || val == "TRUE" || val == "ON") node->irxy = true;
            }
            GetPrivateProfileStringA(sec.c_str(), "irmousegamepad", "__NOTSET__", valBuf, sizeof(valBuf), iniPath.c_str());
            if (std::string(valBuf) != "__NOTSET__") {
                std::string val = ToUpper(valBuf);
                if (val == "1" || val == "TRUE" || val == "ON") node->irmousegamepad = true;
            }
            if (node->irmouse || node->irxy || node->irmousegamepad) {
                found_mode = true;
                break;
            }
        }
        if (!found_mode) {
            node->irmouse = false;
            node->irxy = false;
            node->irmousegamepad = false;
        }
    }

    int activeModeCount = (node->irmouse ? 1 : 0) + (node->irxy ? 1 : 0) + (node->irmousegamepad ? 1 : 0);
    if (activeModeCount > 1) {
        std::cerr << "\n[ERROR] Configuration Conflict: Multiple exclusive IR modes enabled simultaneously!\n"
            << "        Only ONE of [irmouse, irxy, irmousegamepad] may be active at a time.\n"
            << "        Please check your command line arguments or calibration.ini.\n"
            << "        Application will now exit.\n\n";
        exit(EXIT_FAILURE);
    }

    if (!g_sensor_bar_pos_cmd.empty()) {
        node->sensor_bar_is_top = (g_sensor_bar_pos_cmd == "TOP" || g_sensor_bar_pos_cmd == "T");
    }
    else {
        bool found_pos = false;
        for (const auto& sec : sectionsToTry) {
            if (sec.empty()) continue;
            GetPrivateProfileStringA(sec.c_str(), "sensor_bar_position", "__NOTSET__", valBuf, sizeof(valBuf), iniPath.c_str());
            if (std::string(valBuf) != "__NOTSET__") {
                std::string posVal = ToUpper(valBuf);
                node->sensor_bar_is_top = (posVal != "BOTTOM" && posVal != "B");
                found_pos = true;
                break;
            }
        }
        if (!found_pos) node->sensor_bar_is_top = true;
    }

    bool found_inv_x = false;
    for (const auto& sec : sectionsToTry) {
        if (sec.empty()) continue;
        GetPrivateProfileStringA(sec.c_str(), "invert_irx", "__NOTSET__", valBuf, sizeof(valBuf), iniPath.c_str());
        if (std::string(valBuf) == "__NOTSET__") {
            GetPrivateProfileStringA(sec.c_str(), "invert_ir_x", "__NOTSET__", valBuf, sizeof(valBuf), iniPath.c_str());
        }
        if (std::string(valBuf) != "__NOTSET__") {
            std::string invX = ToUpper(valBuf);
            node->invert_ir_x = g_invert_ir_x_cmd || (invX == "1" || invX == "TRUE" || invX == "ON");
            found_inv_x = true;
            break;
        }
    }
    if (!found_inv_x) node->invert_ir_x = g_invert_ir_x_cmd;

    bool found_inv_y = false;
    for (const auto& sec : sectionsToTry) {
        if (sec.empty()) continue;
        GetPrivateProfileStringA(sec.c_str(), "invert_iry", "__NOTSET__", valBuf, sizeof(valBuf), iniPath.c_str());
        if (std::string(valBuf) == "__NOTSET__") {
            GetPrivateProfileStringA(sec.c_str(), "invert_ir_y", "__NOTSET__", valBuf, sizeof(valBuf), iniPath.c_str());
        }
        if (std::string(valBuf) != "__NOTSET__") {
            std::string invY = ToUpper(valBuf);
            node->invert_ir_y = g_invert_ir_y_cmd || (invY == "1" || invY == "TRUE" || invY == "ON");
            found_inv_y = true;
            break;
        }
    }
    if (!found_inv_y) node->invert_ir_y = g_invert_ir_y_cmd;

    bool found_yaw = false;
    for (const auto& sec : sectionsToTry) {
        if (sec.empty()) continue;
        GetPrivateProfileStringA(sec.c_str(), "yaw_offset", "__NOTSET__", valBuf, sizeof(valBuf), iniPath.c_str());
        if (std::string(valBuf) != "__NOTSET__") {
            node->yaw_offset = static_cast<float>(atof(valBuf));
            found_yaw = true;
            break;
        }
    }
    if (!found_yaw) node->yaw_offset = 0.0f;

    bool found_pitch = false;
    for (const auto& sec : sectionsToTry) {
        if (sec.empty()) continue;
        GetPrivateProfileStringA(sec.c_str(), "pitch_offset", "__NOTSET__", valBuf, sizeof(valBuf), iniPath.c_str());
        if (std::string(valBuf) != "__NOTSET__") {
            node->pitch_offset = static_cast<float>(atof(valBuf));
            found_pitch = true;
            break;
        }
    }
    if (!found_pitch) node->pitch_offset = 0.0f;

    bool found_roll = false;
    for (const auto& sec : sectionsToTry) {
        if (sec.empty()) continue;
        GetPrivateProfileStringA(sec.c_str(), "roll_offset", "__NOTSET__", valBuf, sizeof(valBuf), iniPath.c_str());
        if (std::string(valBuf) != "__NOTSET__") {
            node->roll_offset = static_cast<float>(atof(valBuf));
            found_roll = true;
            break;
        }
    }
    if (!found_roll) node->roll_offset = 0.0f;

    bool found_sens = false;
    for (const auto& sec : sectionsToTry) {
        if (sec.empty()) continue;
        GetPrivateProfileStringA(sec.c_str(), "gyro_sensitivity", "__NOTSET__", valBuf, sizeof(valBuf), iniPath.c_str());
        if (std::string(valBuf) != "__NOTSET__") {
            float sens = static_cast<float>(atof(valBuf));
            node->gyro_sensitivity = (sens > 0.0f) ? sens : 1.0f;
            found_sens = true;
            break;
        }
    }
    if (!found_sens) node->gyro_sensitivity = 1.0f;

    bool found_dz = false;
    for (const auto& sec : sectionsToTry) {
        if (sec.empty()) continue;
        GetPrivateProfileStringA(sec.c_str(), "gyro_deadzone", "__NOTSET__", valBuf, sizeof(valBuf), iniPath.c_str());
        if (std::string(valBuf) != "__NOTSET__") {
            float dz = static_cast<float>(atof(valBuf));
            node->gyro_deadzone = (dz > 0.0f) ? dz : 1.0f;
            found_dz = true;
            break;
        }
    }
    if (!found_dz) node->gyro_deadzone = 1.0f;
}

// --- Wiimote Internal Speaker Audio Implementation ---
void PlayWiimoteSpeakerChime(HANDLE devHandle) {
    if (devHandle == INVALID_HANDLE_VALUE || devHandle == NULL) return;

    std::thread([devHandle]() {
        DWORD bytesWritten = 0;
        uint8_t enable_rpt[2] = { 0x14, 0x04 };
        WriteFile(devHandle, enable_rpt, sizeof(enable_rpt), &bytesWritten, NULL);
        Sleep(5);

        uint8_t unmute_rpt[2] = { 0x19, 0x00 };
        WriteFile(devHandle, unmute_rpt, sizeof(unmute_rpt), &bytesWritten, NULL);
        Sleep(5);

        uint8_t reg_write1[22] = { 0x16, 0x04, 0x04, 0xA2, 0x00, 0x09, 0x01, 0x01 };
        WriteFile(devHandle, reg_write1, sizeof(reg_write1), &bytesWritten, NULL);
        Sleep(5);

        uint8_t reg_write2[22] = { 0x16, 0x04, 0x04, 0xA2, 0x00, 0x01, 0x01, 0x08 };
        WriteFile(devHandle, reg_write2, sizeof(reg_write2), &bytesWritten, NULL);
        Sleep(5);

        for (int frame = 0; frame < 30; ++frame) {
            uint8_t sound_rpt[22] = { 0 };
            sound_rpt[0] = 0x18;
            sound_rpt[1] = (20 << 3);

            double freq = (frame < 10) ? 523.25 : (frame < 20) ? 659.25 : 783.99;
            for (int s = 0; s < 20; ++s) {
                int sample_idx = frame * 20 + s;
                double t = (double)sample_idx / 3000.0;
                double val = std::sin(2.0 * 3.141592653589793 * freq * t);
                sound_rpt[2 + s] = static_cast<uint8_t>(128 + static_cast<int>(val * 110.0));
            }

            WriteFile(devHandle, sound_rpt, sizeof(sound_rpt), &bytesWritten, NULL);
            Sleep(6);
        }

        uint8_t mute_rpt[2] = { 0x19, 0x04 };
        WriteFile(devHandle, mute_rpt, sizeof(mute_rpt), &bytesWritten, NULL);
        }).detach();
}

void PrintMonitorHeader(HANDLE hConsole) {
    COORD homePos = { 0, 0 };
    SetConsoleCursorPosition(hConsole, homePos);

    std::cout << "=================================================================================\n";
    std::cout << "         WIIMOTE KMDF DRIVER & BLUETOOTH RECONNECT MONITOR HUD                   \n";
    std::cout << "=================================================================================\n";
    if (g_testmode) {
        std::cout << " Mode: STRICT TEST MODE | Active Telemetry Console Output & Audio Chime Enabled  \n";
    }
    else {
        std::cout << " Mode: ACTIVE SCAN & TELEMETRY MONITOR | Auto-Reconnect: NATIVE KMDF TIMER       \n";
    }
    std::cout << " Press [Ctrl+C] to exit monitor mode.                                            \n";
    std::cout << "---------------------------------------------------------------------------------\n";
}

void WiimoteWorker(WiimoteNode* node) {
    DWORD bytesReturned = 0;
    DeviceIoControl(node->devHandle, IOCTL_WIIMOTE_INITIALIZE, NULL, 0, NULL, 0, &bytesReturned, NULL);

    DWORD bytesWritten = 0;
    uint8_t init_rpt[3] = { 0x12, 0x04, 0x37 };
    WriteFile(node->devHandle, init_rpt, sizeof(init_rpt), &bytesWritten, NULL);

    Sleep(300);

    int current_p_idx = -1;
    uint8_t led_flag = 0x10;
    bool was_connected = false;
    bool is_rumbling = false;

    uint16_t mp_yaw = 0, mp_roll = 0, mp_pitch = 0;
    float mp_speed_yaw = 0.0f, mp_speed_roll = 0.0f, mp_speed_pitch = 0.0f;

    uint8_t nun_x = 128;
    uint8_t nun_y = 128;
    uint16_t nun_ax = 0, nun_ay = 0, nun_az = 0;
    bool nun_c = false;
    bool nun_z = false;

    uint16_t last_nun_ax = 0xFFFF, last_nun_ay = 0xFFFF, last_nun_az = 0xFFFF;
    ULONGLONG last_nun_change_time = GetTickCount64();
    ULONGLONG last_report_change_tick = GetTickCount64();
    uint64_t last_seen_reports = 0;

    while (node->is_active) {
        InputReport37 reportState;

        if (DeviceIoControl(node->devHandle, IOCTL_WIIMOTE_GET_STATE, NULL, 0, &reportState, sizeof(reportState), &bytesReturned, NULL)) {
            if (bytesReturned >= sizeof(InputReport37)) {
                if (node->reports_received > last_seen_reports) {
                    last_seen_reports = node->reports_received.load();
                    last_report_change_tick = GetTickCount64();
                }
                else if ((GetTickCount64() - last_report_change_tick) > 2000) {
                    DeviceIoControl(node->devHandle, IOCTL_WIIMOTE_INITIALIZE, NULL, 0, NULL, 0, &bytesReturned, NULL);
                    WriteFile(node->devHandle, init_rpt, sizeof(init_rpt), &bytesWritten, NULL);
                    current_p_idx = -1;
                    last_report_change_tick = GetTickCount64();
                }

                node->reports_received++;
                node->lastReport = reportState;

                if (reportState.buttons.hex == 0 && reportState.accel_x_msb == 0 && reportState.accel_y_msb == 0 && reportState.accel_z_msb == 0) {
                    was_connected = false;
                    node->is_streaming = false;
                    current_p_idx = -1;

                    if (!g_testmode) {
                        if (node->irmouse || node->irmousegamepad) {
                            if (node->last_mouse_buttons != 0) {
                                SendFakerInputAbsoluteMouse(node->fakerHandle, node->last_abs_x, node->last_abs_y, 0, 0);
                                node->last_mouse_buttons = 0;
                            }
                        }
                        if (!node->irmouse) {
                            if (node->ds4_target) {
                                DS4_REPORT empty_report{};
                                empty_report.bThumbLX = 128;
                                empty_report.bThumbLY = 128;
                                empty_report.bThumbRX = 128;
                                empty_report.bThumbRY = 128;
                                empty_report.wButtons = DS4Btn::DPad_None;
                                vigem_target_ds4_update(g_vigem, node->ds4_target, empty_report);
                            }
                        }
                    }
                    Sleep(10);
                    continue;
                }

                if (!was_connected) {
                    was_connected = true;
                    current_p_idx = -1;
                }

                node->is_streaming = true;

                int p_idx = node->player_index.load();
                if (p_idx != current_p_idx && p_idx >= 0) {
                    led_flag = 0x10 << (p_idx < 2 ? p_idx : 0);
                    uint8_t led_buf[2] = { 0x11, static_cast<uint8_t>(led_flag | (is_rumbling ? 0x01 : 0x00)) };
                    if (WriteFile(node->devHandle, led_buf, sizeof(led_buf), &bytesWritten, NULL) && bytesWritten == sizeof(led_buf)) {
                        current_p_idx = p_idx;
                    }
                }

                bool current_home = reportState.buttons.Home();
                if (g_testmode && current_home && !node->last_home_pressed) {
                    PlayWiimoteSpeakerChime(node->devHandle);
                }
                node->last_home_pressed = current_home;

                bool is_mp = reportState.ext.gyro.is_mp_data;

                if (is_mp) {
                    mp_yaw = reportState.ext.gyro.GetYaw();
                    mp_roll = reportState.ext.gyro.GetRoll();
                    mp_pitch = reportState.ext.gyro.GetPitch();

                    bool yaw_slow = reportState.ext.gyro.yaw_slow;
                    bool roll_slow = reportState.ext.gyro.roll_slow;
                    bool pitch_slow = reportState.ext.gyro.pitch_slow;

                    float yaw_center = 8063.0f + node->yaw_offset;
                    float pitch_center = 8063.0f + node->pitch_offset;
                    float roll_center = 8063.0f + node->roll_offset;

                    mp_speed_yaw = -(static_cast<float>(mp_yaw) - yaw_center) * (yaw_slow ? 0.05f : 0.25f);
                    mp_speed_roll = -(static_cast<float>(mp_roll) - roll_center) * (roll_slow ? 0.05f : 0.25f);
                    mp_speed_pitch = -(static_cast<float>(mp_pitch) - pitch_center) * (pitch_slow ? 0.05f : 0.25f);

                    node->last_speed_yaw = mp_speed_yaw;
                    node->last_speed_pitch = mp_speed_pitch;
                    node->last_speed_roll = mp_speed_roll;
                }
                else {
                    uint16_t new_ax = reportState.ext.nunchuk.AccelX();
                    uint16_t new_ay = reportState.ext.nunchuk.AccelY();
                    uint16_t new_az = reportState.ext.nunchuk.AccelZ();

                    if (new_ax != last_nun_ax || new_ay != last_nun_ay || new_az != last_nun_az) {
                        last_nun_ax = new_ax;
                        last_nun_ay = new_ay;
                        last_nun_az = new_az;
                        last_nun_change_time = GetTickCount64();
                    }

                    nun_x = reportState.ext.nunchuk.sx;
                    nun_y = reportState.ext.nunchuk.sy;
                    nun_ax = new_ax;
                    nun_ay = new_ay;
                    nun_az = new_az;
                    uint8_t ext5 = reportState.ext.raw[5];
                    nun_z = !((ext5 >> 2) & 0x01);
                    nun_c = !((ext5 >> 3) & 0x01);
                }

                if ((GetTickCount64() - last_nun_change_time) > 350) {
                    node->has_nunchuk = false;
                    nun_x = 128;
                    nun_y = 128;
                    nun_c = false;
                    nun_z = false;
                }
                else {
                    node->has_nunchuk = true;
                }

                node->last_nun_x = nun_x;
                node->last_nun_y = nun_y;
                node->last_nun_acc_x = nun_ax;
                node->last_nun_acc_y = nun_ay;
                node->last_nun_acc_z = nun_az;
                node->last_nun_c = nun_c;
                node->last_nun_z = nun_z;

                uint16_t wm_acc_x = (static_cast<uint16_t>(reportState.accel_x_msb) << 2) | reportState.buttons.AccelBits1();
                uint16_t wm_acc_y = (static_cast<uint16_t>(reportState.accel_y_msb) << 2) | (reportState.buttons.AccelBits2() & 0x01);
                uint16_t wm_acc_z = (static_cast<uint16_t>(reportState.accel_z_msb) << 2) | ((reportState.buttons.AccelBits2() >> 1) & 0x01);

                node->last_wm_acc_x = wm_acc_x;
                node->last_wm_acc_y = wm_acc_y;
                node->last_wm_acc_z = wm_acc_z;

                node->smoothed_acc_x = (node->smoothed_acc_x * 0.85f) + (static_cast<float>(wm_acc_x) * 0.15f);
                node->smoothed_acc_y = (node->smoothed_acc_y * 0.85f) + (static_cast<float>(wm_acc_y) * 0.15f);

                float acc_offset_x = node->smoothed_acc_x - 512.0f;
                float acc_offset_y = node->smoothed_acc_y - 512.0f;
                float acc_offset_z = static_cast<float>(wm_acc_z) - 512.0f;

                // --- SYMMETRIC PIECEWISE EXTENSION & MUTUAL EXCLUSION ---
                bool x_dominates = std::abs(acc_offset_x) > std::abs(acc_offset_y);

                float extended_x = acc_offset_x;
                float extended_y = acc_offset_y;

                // --- Tunable Parameters ---
                float z_overflow_scalar = 1.85f;          // 85% boost to Z-axis overflow to reach threshold easily
                float extreme_tilt_threshold = 244.0f;    // Single threshold for L3/R3 buttons and Mouse Tilt

                if (x_dominates) {
                    if (acc_offset_x > 0) {
                        extended_x = std::min(acc_offset_x, 104.0f);
                        if (acc_offset_x >= 90.0f) {
                            float z_diff = (104.0f - acc_offset_z) * z_overflow_scalar;
                            if (z_diff > 0.0f) extended_x += std::min(z_diff, 144.0f);
                        }
                    }
                    else {
                        extended_x = std::max(acc_offset_x, -104.0f);
                        if (acc_offset_x <= -90.0f) {
                            float z_diff = (104.0f - acc_offset_z) * z_overflow_scalar;
                            if (z_diff > 0.0f) extended_x -= std::min(z_diff, 144.0f);
                        }
                    }
                }
                else {
                    if (acc_offset_y > 0) {
                        extended_y = std::min(acc_offset_y, 104.0f);
                        if (acc_offset_y >= 90.0f) {
                            float z_diff = (104.0f - acc_offset_z) * z_overflow_scalar;
                            if (z_diff > 0.0f) extended_y += std::min(z_diff, 144.0f);
                        }
                    }
                    else {
                        extended_y = std::max(acc_offset_y, -104.0f);
                        if (acc_offset_y <= -90.0f) {
                            float z_diff = (104.0f - acc_offset_z) * z_overflow_scalar;
                            if (z_diff > 0.0f) extended_y -= std::min(z_diff, 144.0f);
                        }
                    }
                }

                // Restore IR horizontal roll tracking base (using strict physical X mapping)
                float norm_x = std::max(-1.0f, std::min(1.0f, acc_offset_x / 100.0f));
                float roll_angle_rad = std::asin(norm_x);
                float roll_angle_deg = roll_angle_rad * (180.0f / 3.14159265f);

                float comp_gx = mp_speed_yaw;
                float comp_gy = mp_speed_pitch;

                if (std::abs(roll_angle_deg) > 5.0f) {
                    float cos_r = std::cos(roll_angle_rad);
                    float sin_r = std::sin(roll_angle_rad);
                    float raw_gx = mp_speed_yaw;
                    float raw_gy = mp_speed_pitch;
                    comp_gx = raw_gx * cos_r + raw_gy * sin_r;
                    comp_gy = -raw_gx * sin_r + raw_gy * cos_r;
                }

                node->EnsureOutputDevices();

                uint16_t ir_x1 = reportState.ir_dots_1_2.GetX1();
                uint16_t ir_y1 = reportState.ir_dots_1_2.GetY1();
                uint16_t ir_x2 = reportState.ir_dots_1_2.GetX2();
                uint16_t ir_y2 = reportState.ir_dots_1_2.GetY2();

                bool d1_valid = (ir_x1 < 1020 && ir_y1 < 1020);
                bool d2_valid = (ir_x2 < 1020 && ir_y2 < 1020);

                uint16_t ir_x = 1023;
                uint16_t ir_y = 1023;

                if (d1_valid && d2_valid) {
                    int mid_x = (static_cast<int>(ir_x1) + static_cast<int>(ir_x2)) / 2;
                    int mid_y = (static_cast<int>(ir_y1) + static_cast<int>(ir_y2)) / 2;

                    ir_x = static_cast<uint16_t>(mid_x);
                    ir_y = static_cast<uint16_t>(mid_y);

                    node->offset_x1 = mid_x - static_cast<int>(ir_x1);
                    node->offset_y1 = mid_y - static_cast<int>(ir_y1);
                    node->offset_x2 = mid_x - static_cast<int>(ir_x2);
                    node->offset_y2 = mid_y - static_cast<int>(ir_y2);

                    node->last_x1 = ir_x1;
                    node->last_y1 = ir_y1;
                    node->last_x2 = ir_x2;
                    node->last_y2 = ir_y2;

                    node->stored_half_w = std::max(10, std::abs(static_cast<int>(ir_x2) - static_cast<int>(ir_x1)) / 2);
                    node->stored_half_h = std::abs(static_cast<int>(ir_y2) - static_cast<int>(ir_y1)) / 2;

                    node->last_center_x = ir_x;
                    node->last_center_y = ir_y;
                    node->ir_calibrated = true;
                    node->has_valid_dots = true;
                }
                else if (d1_valid || d2_valid) {
                    uint16_t vis_x = d1_valid ? ir_x1 : ir_x2;
                    uint16_t vis_y = d1_valid ? ir_y1 : ir_y2;

                    if (node->ir_calibrated) {
                        int dx1 = static_cast<int>(vis_x) - node->last_x1;
                        int dy1 = static_cast<int>(vis_y) - node->last_y1;
                        int dist1_sq = dx1 * dx1 + dy1 * dy1;

                        int dx2 = static_cast<int>(vis_x) - node->last_x2;
                        int dy2 = static_cast<int>(vis_y) - node->last_y2;
                        int dist2_sq = dx2 * dx2 + dy2 * dy2;

                        if (dist1_sq <= dist2_sq) {
                            ir_x = static_cast<uint16_t>(std::clamp(static_cast<int>(vis_x) + node->offset_x1, 0, 1023));
                            ir_y = static_cast<uint16_t>(std::clamp(static_cast<int>(vis_y) + node->offset_y1, 0, 767));
                            node->last_x1 = vis_x;
                            node->last_y1 = vis_y;
                            node->last_x2 = vis_x - (node->offset_x1 * 2);
                            node->last_y2 = vis_y - (node->offset_y1 * 2);
                        }
                        else {
                            ir_x = static_cast<uint16_t>(std::clamp(static_cast<int>(vis_x) + node->offset_x2, 0, 1023));
                            ir_y = static_cast<uint16_t>(std::clamp(static_cast<int>(vis_y) + node->offset_y2, 0, 767));
                            node->last_x2 = vis_x;
                            node->last_y2 = vis_y;
                            node->last_x1 = vis_x - (node->offset_x2 * 2);
                            node->last_y1 = vis_y - (node->offset_y2 * 2);
                        }
                    }
                    else {
                        ir_x = vis_x;
                        ir_y = vis_y;
                    }

                    node->last_center_x = ir_x;
                    node->last_center_y = ir_y;
                    node->has_valid_dots = true;
                }
                else {
                    node->has_valid_dots = false;
                }

                node->last_d1_valid = d1_valid;
                node->last_d2_valid = d2_valid;
                node->last_roll_angle_deg = roll_angle_deg;

                if (node->has_valid_dots && ir_x < 1020 && ir_y < 1020) {
                    float cos_r = std::cos(roll_angle_rad);
                    float sin_r = std::sin(roll_angle_rad);

                    float d_x = static_cast<float>(ir_x) - 512.0f;
                    float d_y = (static_cast<float>(ir_y) - 384.0f) * (512.0f / 384.0f);

                    float rot_x = d_x * cos_r + d_y * sin_r;
                    float rot_y = -d_x * sin_r + d_y * cos_r;

                    ir_x = static_cast<uint16_t>(std::clamp(static_cast<int>(std::round(rot_x + 512.0f)), 0, 1023));
                    ir_y = static_cast<uint16_t>(std::clamp(static_cast<int>(std::round(rot_y * (384.0f / 512.0f) + 384.0f)), 0, 767));
                }

                if (!g_testmode && (node->irmouse || node->irmousegamepad)) {
                    double norm_x_val = 0.5;
                    double norm_y = 0.5;

                    if (ir_x < 1020 && ir_y < 1020) {
                        double raw_x = node->invert_ir_x ? static_cast<double>(ir_x) : (1023.0 - static_cast<double>(ir_x));
                        double centered_x = (raw_x - 512.0) * 1.5;
                        double scaled_raw_x = std::max(0.0, std::min(1023.0, 512.0 + centered_x));
                        norm_x_val = scaled_raw_x / 1023.0;

                        double centered_y = (static_cast<double>(ir_y) - 384.0) * 1.5;
                        double scaled_raw_y = std::max(0.0, std::min(767.0, 384.0 + centered_y));
                        double y_min = node->sensor_bar_is_top ? 40.0 : 0.0;
                        double y_max = node->sensor_bar_is_top ? 767.0 : 727.0;

                        norm_y = (scaled_raw_y - y_min) / (y_max - y_min);
                        norm_y = std::max(0.0, std::min(1.0, norm_y));

                        if (node->invert_ir_y) {
                            norm_y = 1.0 - norm_y;
                        }
                    }

                    USHORT abs_x = node->last_abs_x;
                    USHORT abs_y = node->last_abs_y;
                    bool ir_active = (node->has_valid_dots && ir_x < 1020 && ir_y < 1020);
                    if (ir_active) {
                        USHORT target_abs_x = static_cast<USHORT>(std::max(0.0, std::min(32767.0, norm_x_val * 32767.0)));
                        USHORT target_abs_y = static_cast<USHORT>(std::max(0.0, std::min(32767.0, norm_y * 32767.0)));

                        abs_x = static_cast<USHORT>((node->last_abs_x * 7 + target_abs_x * 3) / 10);
                        abs_y = static_cast<USHORT>((node->last_abs_y * 7 + target_abs_y * 3) / 10);

                        node->last_abs_x = abs_x;
                        node->last_abs_y = abs_y;
                    }

                    if (node->fakerHandle != INVALID_HANDLE_VALUE) {
                        BYTE mouse_buttons = 0;
                        BYTE wheel = 0;

                        if (node->irmouse) {
                            if (reportState.buttons.A())     mouse_buttons |= 0x01;
                            if (reportState.buttons.B())     mouse_buttons |= 0x02;
                            if (reportState.buttons.Home())  mouse_buttons |= 0x04;
                            if (reportState.buttons.Minus()) mouse_buttons |= 0x08;
                            if (reportState.buttons.Plus())  mouse_buttons |= 0x10;

                            if (extended_y > extreme_tilt_threshold)  mouse_buttons |= 0x08;
                            if (extended_y < -extreme_tilt_threshold) mouse_buttons |= 0x10;

                            if (reportState.buttons.Up())    wheel = 1;
                            if (reportState.buttons.Down())  wheel = (BYTE)-1;
                        }

                        if (ir_active || mouse_buttons != node->last_mouse_buttons || wheel != 0) {
                            SendFakerInputAbsoluteMouse(node->fakerHandle, abs_x, abs_y, mouse_buttons, wheel);
                            node->last_mouse_buttons = mouse_buttons;
                        }
                    }
                }

                if (!g_testmode && !node->irmouse) {
                    if (node->ds4_target) {
                        std::uint16_t wButtons = DS4Btn::DPad_None;
                        std::uint8_t bSpecial = 0;

                        if (reportState.buttons.A())     wButtons |= DS4Btn::Cross;
                        if (reportState.buttons.B())     wButtons |= DS4Btn::Circle;
                        if (reportState.buttons.One())   wButtons |= DS4Btn::Square;
                        if (reportState.buttons.Two())   wButtons |= DS4Btn::Triangle;
                        if (reportState.buttons.Plus())  wButtons |= DS4Btn::Options;
                        if (reportState.buttons.Minus()) wButtons |= DS4Btn::Share;
                        if (reportState.buttons.Home())  bSpecial |= DS4Btn::Special_PS;

                        bool up = reportState.buttons.Up();
                        bool down = reportState.buttons.Down();
                        bool left = reportState.buttons.Left();
                        bool right = reportState.buttons.Right();

                        wButtons &= ~0x0F;
                        if (up && right)        wButtons |= DS4Btn::DPad_NorthEast;
                        else if (up && left)    wButtons |= DS4Btn::DPad_NorthWest;
                        else if (down && right) wButtons |= DS4Btn::DPad_SouthEast;
                        else if (down && left)  wButtons |= DS4Btn::DPad_SouthWest;
                        else if (up)            wButtons |= DS4Btn::DPad_North;
                        else if (down)          wButtons |= DS4Btn::DPad_South;
                        else if (left)          wButtons |= DS4Btn::DPad_West;
                        else if (right)         wButtons |= DS4Btn::DPad_East;
                        else                    wButtons |= DS4Btn::DPad_None;

                        // L3 / R3 Pitch Buttons
                        if (extended_y >= extreme_tilt_threshold)  wButtons |= DS4Btn::L3;
                        if (extended_y <= -extreme_tilt_threshold) wButtons |= DS4Btn::R3;

                        std::uint8_t rx = 128;
                        std::uint8_t ry = 128;
                        if (node->has_nunchuk) {
                            rx = nun_x;
                            ry = 255 - nun_y;

                            if (nun_c) wButtons |= DS4Btn::L1;
                            if (nun_z) wButtons |= DS4Btn::R1;
                        }

                        std::int16_t raw_lx = 0;
                        std::int16_t raw_ly = 0;

                        if (node->irxy) {
                            if (node->has_valid_dots && ir_x < 1020 && ir_y < 1020) {
                                int centered_x = 512 - static_cast<int>(ir_x);
                                int scaled_x = static_cast<int>(std::round((centered_x * 1.5 * 32767.0) / 512.0));
                                raw_lx = static_cast<SHORT>(std::max(-32768, std::min(scaled_x, 32767)));

                                int center_y_ref = node->sensor_bar_is_top ? (384 - 60) : (384 + 60);
                                int centered_y = center_y_ref - static_cast<int>(ir_y);
                                int scaled_y = static_cast<int>(std::round((centered_y * 1.5 * 32767.0) / 384.0));
                                raw_ly = static_cast<SHORT>(std::max(-32768, std::min(scaled_y, 32767)));

                                if (node->invert_ir_x) raw_lx = -raw_lx;
                                if (node->invert_ir_y) raw_ly = -raw_ly;
                            }
                        }
                        else {
                            raw_lx = ScaleGyro(comp_gx, node->gyro_sensitivity, node->gyro_deadzone);
                            raw_ly = ScaleGyro(comp_gy, node->gyro_sensitivity, node->gyro_deadzone);
                        }

                        int ds4_lx_int = (raw_lx + 32768) / 256;
                        int ds4_ly_int = (32767 - raw_ly) / 256;

                        std::uint8_t lx = static_cast<std::uint8_t>(std::clamp(ds4_lx_int, 0, 255));
                        std::uint8_t ly = static_cast<std::uint8_t>(std::clamp(ds4_ly_int, 0, 255));

                        std::uint8_t lt = 0;
                        std::uint8_t rt = 0;

                        float trigger_deadzone = 30.0f;
                        float trigger_max_extension = 248.0f;
                        float trigger_mult = 255.0f / (trigger_max_extension - trigger_deadzone);

                        if (extended_x > trigger_deadzone) {
                            rt = static_cast<std::uint8_t>(std::min(255.0f, (extended_x - trigger_deadzone) * trigger_mult));
                        }
                        else if (extended_x < -trigger_deadzone) {
                            lt = static_cast<std::uint8_t>(std::min(255.0f, (-extended_x - trigger_deadzone) * trigger_mult));
                        }

                        if (lt > 0) wButtons |= DS4Btn::L2;
                        if (rt > 0) wButtons |= DS4Btn::R2;

                        DS4_REPORT ds4_report{};
                        ds4_report.wButtons = wButtons;
                        ds4_report.bSpecial = bSpecial;
                        ds4_report.bTriggerL = lt;
                        ds4_report.bTriggerR = rt;
                        ds4_report.bThumbLX = lx;
                        ds4_report.bThumbLY = ly;
                        ds4_report.bThumbRX = rx;
                        ds4_report.bThumbRY = ry;

                        vigem_target_ds4_update(g_vigem, node->ds4_target, ds4_report);
                    }
                }

                // --- Rumble handling: Perfect DS4 Fallback logic & Autostop ---
                bool game_wants = node->game_wants_rumble.load();

                // Emulate DS4Windows stuck rumble autostop (3000ms timeout)
                if (game_wants && (GetTickCount64() - node->last_rumble_update_time.load()) > 3000) {
                    game_wants = false;
                    node->game_wants_rumble = false;
                }

                bool holding_a_and_b = (g_testmode && reportState.buttons.A() && reportState.buttons.B());
                bool current_wants_rumble = game_wants || holding_a_and_b;

                if (current_wants_rumble != is_rumbling) {
                    is_rumbling = current_wants_rumble;
                    uint8_t rumble_buf[2] = { 0x11, static_cast<uint8_t>(led_flag | (is_rumbling ? 0x01 : 0x00)) };
                    WriteFile(node->devHandle, rumble_buf, sizeof(rumble_buf), &bytesWritten, NULL);
                }

            }
        }
        else {
            break;
        }
        Sleep(10);
    }

    node->RemoveOutputDevices();
    node->is_active = false;
    node->is_streaming = false;
    std::cout << "[MONITOR] Connection closed for Player " << (node->player_index.load() + 1) << ". Entering active driver scan mode...\n";
}

int main(int argc, char* argv[])
{
    StartDisplayChangeMonitorThread();

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];

        std::string lower_arg = arg;
        std::transform(lower_arg.begin(), lower_arg.end(), lower_arg.begin(), ::tolower);

        if (lower_arg == "testmode" || lower_arg == "test") {
            g_testmode = true;
        }
        else if (lower_arg == "irmousegamepad") {
            g_irmousegamepad_cmd = true;
            g_cmd_mode_specified = true;
        }
        else if (lower_arg == "irmouse") {
            g_irmouse_cmd = true;
            g_cmd_mode_specified = true;
        }
        else if (lower_arg == "irxy") {
            g_irxy_cmd = true;
            g_cmd_mode_specified = true;
        }

        if (lower_arg == "-t") {
            g_sensor_bar_pos_cmd = "TOP";
        }
        else if (lower_arg == "-b") {
            g_sensor_bar_pos_cmd = "BOTTOM";
        }

        if (lower_arg == "-invert_irx") {
            g_invert_ir_x_cmd = true;
        }
        if (lower_arg == "-invert_iry") {
            g_invert_ir_y_cmd = true;
        }
    }

    int cmdModeCount = (g_irmouse_cmd ? 1 : 0) + (g_irxy_cmd ? 1 : 0) + (g_irmousegamepad_cmd ? 1 : 0);
    if (cmdModeCount > 1) {
        std::cerr << "\n[ERROR] Command Line Conflict: Multiple exclusive IR modes specified!\n"
            << "        Only ONE of [irmouse, irxy, irmousegamepad] can be enabled at a time.\n"
            << "        Application exiting.\n\n";
        return EXIT_FAILURE;
    }

    HANDLE hConsole = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD dwMode = 0;
    if (GetConsoleMode(hConsole, &dwMode)) {
        dwMode |= 0x0004; // ENABLE_VIRTUAL_TERMINAL_PROCESSING
        SetConsoleMode(hConsole, dwMode);
    }

    CONSOLE_CURSOR_INFO cursorInfo;
    if (GetConsoleCursorInfo(hConsole, &cursorInfo)) {
        cursorInfo.bVisible = FALSE;
        SetConsoleCursorInfo(hConsole, &cursorInfo);
    }

    char exePath[MAX_PATH];
    GetModuleFileNameA(NULL, exePath, MAX_PATH);
    std::string exeStr(exePath);
    std::string iniPath = exeStr.substr(0, exeStr.find_last_of("\\/")) + "\\calibration.ini";
    EnsureCalibrationFileExists(iniPath);

    if (!g_testmode) {
        g_vigem = vigem_alloc();
        if (!g_vigem) {
            std::cerr << "[VIGEM] Failed to allocate ViGEm client!\n";
            return 1;
        }
        VIGEM_ERROR vigem_res = vigem_connect(g_vigem);
        if (!VIGEM_SUCCESS(vigem_res)) {
            std::cerr << "[VIGEM] ViGEmBus connection failed: 0x" << std::hex << vigem_res << "\n";
            vigem_free(g_vigem);
            g_vigem = nullptr;
            return 1;
        }
    }

    std::vector<std::unique_ptr<WiimoteNode>> active_nodes;

    while (true) {
        UpdateScreenResolution();

        for (auto it = active_nodes.begin(); it != active_nodes.end(); ) {
            if (!(*it)->is_active) {
                if ((*it)->devHandle != INVALID_HANDLE_VALUE) {
                    CancelIoEx((*it)->devHandle, NULL);
                }
                if ((*it)->worker.joinable()) (*it)->worker.join();

                (*it)->RemoveOutputDevices();

                if ((*it)->devHandle != INVALID_HANDLE_VALUE) {
                    CloseHandle((*it)->devHandle);
                }
                it = active_nodes.erase(it);
            }
            else {
                ++it;
            }
        }

        HDEVINFO deviceInfoTable = SetupDiGetClassDevs(&GUID_DEVINTERFACE_WIIMOTE_BRIDGE, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
        if (deviceInfoTable != INVALID_HANDLE_VALUE) {
            SP_DEVICE_INTERFACE_DATA interfaceData;
            interfaceData.cbSize = sizeof(SP_DEVICE_INTERFACE_DATA);
            DWORD index = 0;

            while (SetupDiEnumDeviceInterfaces(deviceInfoTable, NULL, &GUID_DEVINTERFACE_WIIMOTE_BRIDGE, index, &interfaceData)) {
                DWORD requiredLength = 0;
                SetupDiGetDeviceInterfaceDetailW(deviceInfoTable, &interfaceData, NULL, 0, &requiredLength, NULL);

                PSP_DEVICE_INTERFACE_DETAIL_DATA_W detailData = (PSP_DEVICE_INTERFACE_DETAIL_DATA_W)LocalAlloc(LPTR, requiredLength);
                detailData->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);

                SP_DEVINFO_DATA devInfoData;
                devInfoData.cbSize = sizeof(SP_DEVINFO_DATA);

                if (SetupDiGetDeviceInterfaceDetailW(deviceInfoTable, &interfaceData, detailData, requiredLength, NULL, &devInfoData)) {
                    std::wstring currentPath = detailData->DevicePath;

                    bool already_connected = false;
                    for (const auto& node : active_nodes) {
                        if (node->devicePath == currentPath && node->is_active) {
                            already_connected = true;
                            break;
                        }
                    }

                    if (!already_connected && active_nodes.size() < 2) {
                        HANDLE hDev = CreateFileW(currentPath.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);

                        if (hDev != INVALID_HANDLE_VALUE) {
                            char hwIdBuf[512] = { 0 };
                            SetupDiGetDeviceRegistryPropertyA(deviceInfoTable, &devInfoData, SPDRP_HARDWAREID, NULL, (PBYTE)hwIdBuf, sizeof(hwIdBuf), NULL);
                            std::string exactHwId = ToUpper(hwIdBuf);

                            char instanceIdBuf[512] = {};
                            CM_Get_Device_IDA(devInfoData.DevInst, instanceIdBuf, sizeof(instanceIdBuf), 0);
                            std::string exactInstanceId = instanceIdBuf;

                            bool slots[2] = { false };
                            for (const auto& node : active_nodes) {
                                if (node->player_index >= 0 && node->player_index < 2) {
                                    slots[node->player_index] = true;
                                }
                            }
                            int new_index = 0;
                            while (new_index < 2 && slots[new_index]) new_index++;

                            auto newNode = std::make_unique<WiimoteNode>();
                            newNode->devicePath = currentPath;
                            newNode->hardware_id = exactHwId;
                            newNode->instance_id = exactInstanceId;
                            newNode->devHandle = hDev;
                            newNode->player_index = new_index;
                            newNode->is_active = true;
                            newNode->is_streaming = false;

                            LoadCalibration(newNode.get(), iniPath);
                            newNode->EnsureOutputDevices();

                            newNode->worker = std::thread(WiimoteWorker, newNode.get());
                            active_nodes.push_back(std::move(newNode));
                        }
                    }
                }
                LocalFree(detailData);
                index++;
            }
            SetupDiDestroyDeviceInfoList(deviceInfoTable);
        }

        PrintMonitorHeader(hConsole);

        char statusBuf[128];
        int len = sprintf_s(statusBuf, " Active Controllers: %zu / 2 | ViGEm Client: %s | Screen: %dx%d",
            active_nodes.size(), g_testmode ? "BYPASSED" : "OK", g_screenW.load(), g_screenH.load());
        while (len < 80 && len < (int)sizeof(statusBuf) - 1) {
            statusBuf[len++] = ' ';
        }
        statusBuf[len] = '\0';
        std::cout << statusBuf << "\n";
        std::cout << "---------------------------------------------------------------------------------\n";

        if (active_nodes.empty()) {
            std::cout << " [STATUS] Waiting for Wiimotes... Press 1+2 on Wiimote to sync via Bluetooth.   \n";
            std::cout << "          Driver will automatically detect and bind connected devices.          \n";
            std::cout << "---------------------------------------------------------------------------------\n";
        }
        else {
            for (size_t i = 0; i < active_nodes.size(); ++i) {
                const auto& node = active_nodes[i];
                if (node && node->is_active) {
                    LoadCalibration(node.get(), iniPath);

                    char invBuf[32] = "";
                    if (node->invert_ir_x && node->invert_ir_y) strcpy_s(invBuf, "-InvX-InvY");
                    else if (node->invert_ir_x) strcpy_s(invBuf, "-InvX");
                    else if (node->invert_ir_y) strcpy_s(invBuf, "-InvY");

                    if (g_testmode) {
                        char line1[256], line2[256], line3[256], line4[256], line5[256], line6[256], line7[256], line8[256];

#pragma warning(push)
#pragma warning(disable: 6386)
                        int l1 = sprintf_s(line1, " [P%d] Status: %-12s | Reports: %-10llu | HW: %-24s | Battery: %3u",
                            node->player_index.load() + 1,
                            node->is_streaming.load() ? "ACTIVE" : "DISCONNECTED",
                            node->reports_received.load(),
                            node->hardware_id.substr(0, 24).c_str(),
                            node->lastReport.battery);
                        while (l1 < 80 && l1 < (int)sizeof(line1) - 1) line1[l1++] = ' ';
                        line1[l1] = '\0';

                        int l2 = sprintf_s(line2, "      Nunchuk Extension: %-14s",
                            node->has_nunchuk ? "CONNECTED" : "DISCONNECTED");
                        while (l2 < 80 && l2 < (int)sizeof(line2) - 1) line2[l2++] = ' ';
                        line2[l2] = '\0';

                        int l3 = sprintf_s(line3, "      FakerInput Status: %-8s | ViGEm Status: %-8s (DS4)",
                            (node->fakerHandle != INVALID_HANDLE_VALUE) ? "Active" : (g_testmode ? "BYPASS" : "Inactive"),
                            (node->ds4_target != nullptr) ? "Active" : (g_testmode ? "BYPASS" : "Inactive"));
                        while (l3 < 80 && l3 < (int)sizeof(line3) - 1) line3[l3++] = ' ';
                        line3[l3] = '\0';

                        int l4 = sprintf_s(line4, "      Calibration INI: Yaw:%.1f Pitch:%.1f Roll:%.1f Sens:%.1fx DZ:%.1f | IR-Mode:%s (%s%s)",
                            node->yaw_offset, node->pitch_offset, node->roll_offset,
                            node->gyro_sensitivity, node->gyro_deadzone,
                            node->irmouse ? "Mouse" : (node->irxy ? "XY-Joy" : (node->irmousegamepad ? "Hybrid" : "Inactive")),
                            node->sensor_bar_is_top ? "Top" : "Bottom",
                            invBuf);
                        while (l4 < 80 && l4 < (int)sizeof(line4) - 1) line4[l4++] = ' ';
                        line4[l4] = '\0';

                        int l5 = sprintf_s(line5, "      MotionPlus Gyro (deg/s) -> Yaw: %6.1f | Pitch: %6.1f | Roll: %6.1f",
                            node->last_speed_yaw, node->last_speed_pitch, node->last_speed_roll);
                        while (l5 < 80 && l5 < (int)sizeof(line5) - 1) line5[l5++] = ' ';
                        line5[l5] = '\0';

                        int l6 = sprintf_s(line6, "      IR Status: Dots: %s %s | Roll: %5.1f deg | Center: (%4u, %4u) | Half-Offset: %3dpx",
                            node->last_d1_valid ? "D1" : "--",
                            node->last_d2_valid ? "D2" : "--",
                            node->last_roll_angle_deg,
                            node->last_center_x,
                            node->last_center_y,
                            node->stored_half_w);
                        while (l6 < 80 && l6 < (int)sizeof(line6) - 1) line6[l6++] = ' ';
                        line6[l6] = '\0';

                        int l7;
                        if (g_testmode) {
                            l7 = sprintf_s(line7, "      Wiimote Accel: X:%4u Y:%4u Z:%4u | D-Pad: %c%c%c%c | Btns: %s %s %s %s %s %s %s | Rumble: %-3s | Beep: %-3s",
                                node->last_wm_acc_x.load(), node->last_wm_acc_y.load(), node->last_wm_acc_z.load(),
                                node->lastReport.buttons.Up() ? 'U' : '-',
                                node->lastReport.buttons.Down() ? 'D' : '-',
                                node->lastReport.buttons.Left() ? 'L' : '-',
                                node->lastReport.buttons.Right() ? 'R' : '-',
                                node->lastReport.buttons.A() ? "[A]" : "   ",
                                node->lastReport.buttons.B() ? "[B]" : "   ",
                                node->lastReport.buttons.One() ? "[1]" : "   ",
                                node->lastReport.buttons.Two() ? "[2]" : "   ",
                                node->lastReport.buttons.Plus() ? "[+]" : "   ",
                                node->lastReport.buttons.Minus() ? "[-]" : "   ",
                                node->lastReport.buttons.Home() ? "[H]" : "   ",
                                (node->game_wants_rumble.load() || (node->lastReport.buttons.A() && node->lastReport.buttons.B())) ? "ON" : "OFF",
                                node->lastReport.buttons.Home() ? "ON" : "OFF");
                        }
                        else {
                            l7 = sprintf_s(line7, "      Wiimote Accel: X:%4u Y:%4u Z:%4u | D-Pad: %c%c%c%c | Btns: %s %s %s %s %s %s %s",
                                node->last_wm_acc_x.load(), node->last_wm_acc_y.load(), node->last_wm_acc_z.load(),
                                node->lastReport.buttons.Up() ? 'U' : '-',
                                node->lastReport.buttons.Down() ? 'D' : '-',
                                node->lastReport.buttons.Left() ? 'L' : '-',
                                node->lastReport.buttons.Right() ? 'R' : '-',
                                node->lastReport.buttons.A() ? "[A]" : "   ",
                                node->lastReport.buttons.B() ? "[B]" : "   ",
                                node->lastReport.buttons.One() ? "[1]" : "   ",
                                node->lastReport.buttons.Two() ? "[2]" : "   ",
                                node->lastReport.buttons.Plus() ? "[+]" : "   ",
                                node->lastReport.buttons.Minus() ? "[-]" : "   ",
                                node->lastReport.buttons.Home() ? "[H]" : "   ");
                        }
                        while (l7 < 80 && l7 < (int)sizeof(line7) - 1) line7[l7++] = ' ';
                        line7[l7] = '\0';

                        int l8 = sprintf_s(line8, "      Nunchuk Accel: X:%4u Y:%4u Z:%4u | Joystick: X:%3u Y:%3u | Btns: %s %s",
                            node->has_nunchuk ? node->last_nun_acc_x.load() : 0,
                            node->has_nunchuk ? node->last_nun_acc_y.load() : 0,
                            node->has_nunchuk ? node->last_nun_acc_z.load() : 0,
                            node->has_nunchuk ? node->last_nun_x.load() : 128,
                            node->has_nunchuk ? node->last_nun_y.load() : 128,
                            (node->has_nunchuk && node->last_nun_c.load()) ? "[C]" : "   ",
                            (node->has_nunchuk && node->last_nun_z.load()) ? "[Z]" : "   ");
                        while (l8 < 80 && l8 < (int)sizeof(line8) - 1) line8[l8++] = ' ';
                        line8[l8] = '\0';
#pragma warning(pop)

                        std::cout << line1 << "\n" << line2 << "\n" << line3 << "\n" << line4 << "\n" << line5 << "\n" << line6 << "\n" << line7 << "\n" << line8 << "\n";
                    }
                    else {
                        // Standard Clean Output Layout
                        char line1[256], line2[256], line3[256];

                        int l1 = sprintf_s(line1, " [P%d] Status: %-11s | HW: %-36s | Battery: %3u",
                            node->player_index.load() + 1,
                            node->is_streaming.load() ? "ACTIVE" : "DISCONNECTED",
                            node->hardware_id.substr(0, 36).c_str(),
                            node->lastReport.battery);
                        while (l1 < 80 && l1 < (int)sizeof(line1) - 1) line1[l1++] = ' ';
                        line1[l1] = '\0';

                        int l2 = sprintf_s(line2, "      FakerInput Status: %-8s | ViGEm Status: %-8s (DS4)",
                            (node->fakerHandle != INVALID_HANDLE_VALUE) ? "Active" : "Inactive",
                            (node->ds4_target != nullptr) ? "Active" : "Inactive");
                        while (l2 < 80 && l2 < (int)sizeof(line2) - 1) line2[l2++] = ' ';
                        line2[l2] = '\0';

                        int l3 = sprintf_s(line3, "      Calibration INI: Yaw:%.1f Pitch:%.1f Roll:%.1f Sens:%.1fx DZ:%.1f | IR-Mode:%s (%s%s)",
                            node->yaw_offset, node->pitch_offset, node->roll_offset,
                            node->gyro_sensitivity, node->gyro_deadzone,
                            node->irmouse ? "Mouse" : (node->irxy ? "XY-Joy" : (node->irmousegamepad ? "Hybrid" : "Inactive")),
                            node->sensor_bar_is_top ? "Top" : "Bottom",
                            invBuf);
                        while (l3 < 80 && l3 < (int)sizeof(line3) - 1) line3[l3++] = ' ';
                        line3[l3] = '\0';

                        std::cout << line1 << "\n" << line2 << "\n" << line3 << "\n";
                    }

                    std::cout << "---------------------------------------------------------------------------------\n";
                }
            }
        }

        Sleep(100);
    }

    if (g_vigem) {
        vigem_disconnect(g_vigem);
        vigem_free(g_vigem);
        g_vigem = nullptr;
    }

    return 0;
}