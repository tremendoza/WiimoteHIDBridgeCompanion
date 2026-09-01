/*
Filename: WiimoteDriver.cpp / main.cpp (Compiled as a .DLL)
*/

#define NOMINMAX
#include <windows.h>
#include <setupapi.h>
#include <initguid.h>
#include <devguid.h>
#include <hidsdi.h>
#include <algorithm>
#include <cmath>
#include <atomic>
#include <thread>
#include <vector>
#include <string>
#include <memory>
#include <mutex>
#include <BluetoothAPIs.h>

#include "../WiimoteHIDBridge/Shared.h"
#include "../WiimoteHIDBridge/WiimoteData.h"

#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "hid.lib")
#pragma comment(lib, "Bthprops.lib")

// DLL Entry Point to prevent LNK2001 unresolved external symbol 'main'
BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved)
{
    UNREFERENCED_PARAMETER(hModule);
    UNREFERENCED_PARAMETER(lpReserved);
    switch (ul_reason_for_call)
    {
    case DLL_PROCESS_ATTACH:
    case DLL_THREAD_ATTACH:
    case DLL_THREAD_DETACH:
    case DLL_PROCESS_DETACH:
        break;
    }
    return TRUE;
}

#pragma pack(push, 1)
struct WiimoteInteropState {
    int playerIndex;
    uint16_t wButtons;
    uint8_t bSpecial;
    uint8_t rxAxis;
    uint8_t ryAxis;
    uint8_t leftStickX;
    uint8_t leftStickY;
    uint8_t rightStickX;
    uint8_t rightStickY;
    int16_t accelX;
    int16_t accelY;
    int16_t accelZ;
    int16_t gyroPitch;
    int16_t gyroYaw;
    int16_t gyroRoll;
    uint8_t batteryLevel; // Battery level byte (0x00 - 0xFF)
};
#pragma pack(pop)

typedef void(__stdcall* WiimoteStateCallback)(WiimoteInteropState state);

static WiimoteStateCallback g_CSharpCallback = nullptr;
static std::thread g_mainLoopThread;
static std::mutex g_nodesMutex;
static std::atomic<bool> g_running{ false };

static const GUID GUID_DEVINTERFACE_HID = {
    0x4D1E55B2, 0xF16F, 0x11CF, { 0x88, 0xCB, 0x00, 0x11, 0x11, 0x00, 0x00, 0x30 }
};

#define FAKERINPUT_VID 0xFE0F
#define FAKERINPUT_PID 0x00FF
#define REPORTID_CONTROL 0x40
#define REPORTID_ABSOLUTE_MOUSE 0x04
#define REPORTID_CHECK_API_VERSION 0x41
#define CONTROL_REPORT_SIZE 0x41
#define FAKERINPUT_MIN_API_VERSION 0x01

#pragma pack(push, 1)
struct FakerInputControlReportHeader { BYTE ReportID; BYTE ReportLength; };
struct FakerInputAbsMouseReport { BYTE ReportID; BYTE Button; USHORT XValue; USHORT YValue; BYTE WheelPosition; };
struct FakerInputAPIVersionReport { BYTE ReportID; UINT32 ApiVersion; };
#pragma pack(pop)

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
    constexpr std::uint16_t DPad_North = 0;
    constexpr std::uint16_t DPad_NorthEast = 1;
    constexpr std::uint16_t DPad_East = 2;
    constexpr std::uint16_t DPad_SouthEast = 3;
    constexpr std::uint16_t DPad_South = 4;
    constexpr std::uint16_t DPad_SouthWest = 5;
    constexpr std::uint16_t DPad_West = 6;
    constexpr std::uint16_t DPad_NorthWest = 7;
    constexpr std::uint16_t DPad_None = 8;
    constexpr std::uint8_t Special_PS = 1 << 0;
    constexpr std::uint8_t Special_Touchpad = 1 << 1;
}

bool g_mouse_cmd = false;
bool g_sensor_bar_is_top = true;
int g_invX_arg = -1;
int g_invY_arg = -1;
int g_inv1X_arg = -1;
int g_inv1Y_arg = -1;
int g_inv2X_arg = -1;
int g_inv2Y_arg = -1;

struct WiimoteNode {
    std::wstring devicePath;
    std::string hardware_id;
    std::string instance_id;
    HANDLE devHandle = INVALID_HANDLE_VALUE;
    HANDLE fakerHandle = INVALID_HANDLE_VALUE;

    std::atomic<bool> game_wants_rumble{ false };
    std::atomic<ULONGLONG> last_rumble_update_time{ 0 };

    std::atomic<bool> is_active{ false };
    std::atomic<bool> is_streaming{ false };
    std::atomic<uint64_t> reports_received{ 0 };
    std::atomic<int> player_index{ -1 };
    std::thread worker;

    bool last_home_pressed = false;

    float yaw_offset = 0.0f;
    float pitch_offset = 0.0f;
    float roll_offset = 0.0f;
    float gyro_sensitivity = 1.0f;
    float gyro_deadzone = 1.0f;
    bool invert_x = false;
    bool invert_y = false;

    InputReport37 lastReport{};
    float last_speed_yaw = 0.0f;
    float last_speed_pitch = 0.0f;
    float last_speed_roll = 0.0f;
    bool has_nunchuk = false;

    std::atomic<uint16_t> last_wm_acc_x{ 512 };
    std::atomic<uint16_t> last_wm_acc_y{ 512 };
    std::atomic<uint16_t> last_wm_acc_z{ 512 };

    std::atomic<uint8_t> last_nun_x{ 128 };
    std::atomic<uint8_t> last_nun_y{ 128 };
    std::atomic<uint16_t> last_nun_acc_x{ 512 };
    std::atomic<uint16_t> last_nun_acc_y{ 512 };
    std::atomic<uint16_t> last_nun_acc_z{ 512 };
    std::atomic<bool> last_nun_c{ false };
    std::atomic<bool> last_nun_z{ false };

    bool ir_calibrated = false;
    int offset_x1 = -35, offset_y1 = 0;
    int offset_x2 = 35, offset_y2 = 0;
    int last_x1 = 480, last_y1 = 384;
    int last_x2 = 540, last_y2 = 384;
    int last_center_x = 512, last_center_y = 384;
    int stored_half_w = 35, stored_half_h = 0;
    bool has_valid_dots = false;
    bool last_d1_valid = false, last_d2_valid = false;
    float last_roll_angle_deg = 0.0f;
    float smoothed_acc_x = 512.0f, smoothed_acc_y = 512.0f;

    USHORT last_abs_x = 16383, last_abs_y = 16383;
    BYTE last_mouse_buttons = 0;
    ULONGLONG last_attach_attempt_time = 0;

    ~WiimoteNode() {
        RemoveOutputDevices();
    }

    void RemoveOutputDevices() {
        if (fakerHandle != INVALID_HANDLE_VALUE) {
            CloseHandle(fakerHandle);
            fakerHandle = INVALID_HANDLE_VALUE;
        }
    }
};

static std::vector<std::unique_ptr<WiimoteNode>> g_active_nodes;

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
    DWORD index = 0, foundCount = 0;
    HANDLE resultHandle = INVALID_HANDLE_VALUE;

    while (SetupDiEnumDeviceInterfaces(deviceInfoSet, nullptr, &GUID_DEVINTERFACE_HID, index++, &interfaceData)) {
        DWORD requiredSize = 0;
        SetupDiGetDeviceInterfaceDetailW(deviceInfoSet, &interfaceData, nullptr, 0, &requiredSize, nullptr);
        std::vector<BYTE> detailBuffer(requiredSize);
        auto* detailData = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(detailBuffer.data());
        if (!detailData) continue;
        detailData->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);

        if (!SetupDiGetDeviceInterfaceDetailW(deviceInfoSet, &interfaceData, detailData, requiredSize, nullptr, nullptr)) continue;

        HANDLE hDeviceCandidate = CreateFileW(detailData->DevicePath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hDeviceCandidate == INVALID_HANDLE_VALUE) hDeviceCandidate = CreateFileW(detailData->DevicePath, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hDeviceCandidate == INVALID_HANDLE_VALUE) continue;

        HIDD_ATTRIBUTES attrib = {};
        attrib.Size = sizeof(HIDD_ATTRIBUTES);
        if (HidD_GetAttributes(hDeviceCandidate, &attrib)) {
            if (attrib.VendorID == FAKERINPUT_VID && attrib.ProductID == FAKERINPUT_PID) {
                BYTE checkBuffer[CONTROL_REPORT_SIZE] = { 0 };
                auto* header = reinterpret_cast<FakerInputControlReportHeader*>(checkBuffer);
                header->ReportID = REPORTID_CONTROL;
                header->ReportLength = sizeof(FakerInputAPIVersionReport);
                auto* verReport = reinterpret_cast<FakerInputAPIVersionReport*>(&checkBuffer[sizeof(FakerInputControlReportHeader)]);
                verReport->ReportID = REPORTID_CHECK_API_VERSION;
                verReport->ApiVersion = FAKERINPUT_MIN_API_VERSION;

                DWORD bytesWritten = 0;
                if (WriteFile(hDeviceCandidate, checkBuffer, CONTROL_REPORT_SIZE, &bytesWritten, nullptr)) {
                    if (foundCount == playerIndex) {
                        resultHandle = hDeviceCandidate;
                        break;
                    }
                    foundCount++;
                }
            }
        }
        CloseHandle(hDeviceCandidate);
    }
    SetupDiDestroyDeviceInfoList(deviceInfoSet);
    return resultHandle;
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
        const char* sections[] = { "Global", "Player1", "Player2", "Player3", "Player4" };
        for (const char* sec : sections) {
            WritePrivateProfileStringA(sec, "yaw_offset", "0.0", iniPath.c_str());
            WritePrivateProfileStringA(sec, "pitch_offset", "0.0", iniPath.c_str());
            WritePrivateProfileStringA(sec, "roll_offset", "0.0", iniPath.c_str());
            WritePrivateProfileStringA(sec, "gyro_sensitivity", "1.0", iniPath.c_str());
            WritePrivateProfileStringA(sec, "gyro_deadzone", "1.0", iniPath.c_str());
            WritePrivateProfileStringA(sec, "invert_x", "0", iniPath.c_str());
            WritePrivateProfileStringA(sec, "invert_y", "0", iniPath.c_str());
        }
    }
}

void LoadCalibration(WiimoteNode* node, const std::string& iniPath) {
    if (!node) return;
    char valBuf[64] = { 0 };

    std::vector<std::string> sectionsToTry;
    if (!node->hardware_id.empty()) sectionsToTry.push_back(node->hardware_id);
    if (!node->instance_id.empty()) sectionsToTry.push_back(node->instance_id);
    sectionsToTry.push_back("Player" + std::to_string(node->player_index.load() + 1));
    sectionsToTry.push_back("Global");

    bool found_yaw = false;
    for (const auto& sec : sectionsToTry) {
        GetPrivateProfileStringA(sec.c_str(), "yaw_offset", "__NOTSET__", valBuf, sizeof(valBuf), iniPath.c_str());
        if (std::string(valBuf) != "__NOTSET__") { node->yaw_offset = static_cast<float>(atof(valBuf)); found_yaw = true; break; }
    }
    if (!found_yaw) node->yaw_offset = 0.0f;

    bool found_pitch = false;
    for (const auto& sec : sectionsToTry) {
        GetPrivateProfileStringA(sec.c_str(), "pitch_offset", "__NOTSET__", valBuf, sizeof(valBuf), iniPath.c_str());
        if (std::string(valBuf) != "__NOTSET__") { node->pitch_offset = static_cast<float>(atof(valBuf)); found_pitch = true; break; }
    }
    if (!found_pitch) node->pitch_offset = 0.0f;

    bool found_roll = false;
    for (const auto& sec : sectionsToTry) {
        GetPrivateProfileStringA(sec.c_str(), "roll_offset", "__NOTSET__", valBuf, sizeof(valBuf), iniPath.c_str());
        if (std::string(valBuf) != "__NOTSET__") { node->roll_offset = static_cast<float>(atof(valBuf)); found_roll = true; break; }
    }
    if (!found_roll) node->roll_offset = 0.0f;

    bool found_sens = false;
    for (const auto& sec : sectionsToTry) {
        GetPrivateProfileStringA(sec.c_str(), "gyro_sensitivity", "__NOTSET__", valBuf, sizeof(valBuf), iniPath.c_str());
        if (std::string(valBuf) != "__NOTSET__") { float sens = static_cast<float>(atof(valBuf)); node->gyro_sensitivity = (sens > 0.0f) ? sens : 1.0f; found_sens = true; break; }
    }
    if (!found_sens) node->gyro_sensitivity = 1.0f;

    bool found_dz = false;
    for (const auto& sec : sectionsToTry) {
        GetPrivateProfileStringA(sec.c_str(), "gyro_deadzone", "__NOTSET__", valBuf, sizeof(valBuf), iniPath.c_str());
        if (std::string(valBuf) != "__NOTSET__") { float dz = static_cast<float>(atof(valBuf)); node->gyro_deadzone = (dz > 0.0f) ? dz : 1.0f; found_dz = true; break; }
    }
    if (!found_dz) node->gyro_deadzone = 1.0f;

    bool found_invx = false;
    for (const auto& sec : sectionsToTry) {
        GetPrivateProfileStringA(sec.c_str(), "invert_x", "__NOTSET__", valBuf, sizeof(valBuf), iniPath.c_str());
        if (std::string(valBuf) != "__NOTSET__") { node->invert_x = (atoi(valBuf) != 0); found_invx = true; break; }
    }
    if (!found_invx) node->invert_x = false;

    bool found_invy = false;
    for (const auto& sec : sectionsToTry) {
        GetPrivateProfileStringA(sec.c_str(), "invert_y", "__NOTSET__", valBuf, sizeof(valBuf), iniPath.c_str());
        if (std::string(valBuf) != "__NOTSET__") { node->invert_y = (atoi(valBuf) != 0); found_invy = true; break; }
    }
    if (!found_invy) node->invert_y = false;

    // Arguments override per-wiimote ini settings
    int pIdx = node->player_index.load();
    if (pIdx == 0) {
        if (g_inv1X_arg != -1) node->invert_x = (g_inv1X_arg == 1);
        if (g_inv1Y_arg != -1) node->invert_y = (g_inv1Y_arg == 1);
    }
    else if (pIdx == 1) {
        if (g_inv2X_arg != -1) node->invert_x = (g_inv2X_arg == 1);
        if (g_inv2Y_arg != -1) node->invert_y = (g_inv2Y_arg == 1);
    }

    // Globals override per-wiimote arguments and ini
    if (g_invX_arg != -1) node->invert_x = (g_invX_arg == 1);
    if (g_invY_arg != -1) node->invert_y = (g_invY_arg == 1);

    // Mouse mode ignores inversion
    if (g_mouse_cmd) {
        node->invert_x = false;
        node->invert_y = false;
    }
}

void WiimoteWorker(WiimoteNode* node) {
    DWORD bytesReturned = 0;
    DeviceIoControl(node->devHandle, IOCTL_WIIMOTE_INITIALIZE, NULL, 0, NULL, 0, &bytesReturned, NULL);

    DWORD bytesWritten = 0;
    uint8_t init_rpt[3] = { 0x12, 0x04, 0x37 };
    WriteFile(node->devHandle, init_rpt, sizeof(init_rpt), &bytesWritten, NULL);
    Sleep(100);

    // Request initial Status Report (0x15) to query battery level
    uint8_t status_req[2] = { 0x15, 0x00 };
    WriteFile(node->devHandle, status_req, sizeof(status_req), &bytesWritten, NULL);
    Sleep(200);

    int current_p_idx = -1;
    uint8_t led_flag = 0x10;
    bool was_connected = false;
    bool is_rumbling = false;

    uint16_t mp_yaw = 0, mp_roll = 0, mp_pitch = 0;
    float mp_speed_yaw = 0.0f, mp_speed_roll = 0.0f, mp_speed_pitch = 0.0f;

    uint8_t nun_x = 128, nun_y = 128;
    uint16_t nun_ax = 0, nun_ay = 0, nun_az = 0;
    bool nun_c = false, nun_z = false;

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

                // Periodically request battery status report (Report 0x15) every 1000 reports (~10s)
                if (node->reports_received % 1000 == 0) {
                    uint8_t req[2] = { 0x15, 0x00 };
                    WriteFile(node->devHandle, req, sizeof(req), &bytesWritten, NULL);
                }

                if (reportState.buttons.hex == 0 && reportState.accel_x_msb == 0 && reportState.accel_y_msb == 0 && reportState.accel_z_msb == 0) {
                    was_connected = false;
                    node->is_streaming = false;
                    current_p_idx = -1;

                    if (g_mouse_cmd && node->last_mouse_buttons != 0) {
                        SendFakerInputAbsoluteMouse(node->fakerHandle, node->last_abs_x, node->last_abs_y, 0, 0);
                        node->last_mouse_buttons = 0;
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
                        last_nun_ax = new_ax; last_nun_ay = new_ay; last_nun_az = new_az;
                        last_nun_change_time = GetTickCount64();
                    }

                    nun_x = reportState.ext.nunchuk.sx;
                    nun_y = reportState.ext.nunchuk.sy;
                    nun_ax = new_ax; nun_ay = new_ay; nun_az = new_az;
                    uint8_t ext5 = reportState.ext.raw[5];
                    nun_z = !((ext5 >> 2) & 0x01);
                    nun_c = !((ext5 >> 3) & 0x01);
                }

                if ((GetTickCount64() - last_nun_change_time) > 350) {
                    node->has_nunchuk = false;
                    nun_x = 128; nun_y = 128; nun_c = false; nun_z = false;
                }
                else {
                    node->has_nunchuk = true;
                }

                uint16_t wm_acc_x = (static_cast<uint16_t>(reportState.accel_x_msb) << 2) | reportState.buttons.AccelBits1();
                uint16_t wm_acc_y = (static_cast<uint16_t>(reportState.accel_y_msb) << 2) | (reportState.buttons.AccelBits2() & 0x01);
                uint16_t wm_acc_z = (static_cast<uint16_t>(reportState.accel_z_msb) << 2) | ((reportState.buttons.AccelBits2() >> 1) & 0x01);

                node->smoothed_acc_x = (node->smoothed_acc_x * 0.85f) + (static_cast<float>(wm_acc_x) * 0.15f);
                node->smoothed_acc_y = (node->smoothed_acc_y * 0.85f) + (static_cast<float>(wm_acc_y) * 0.15f);

                float acc_offset_x = node->smoothed_acc_x - 512.0f;
                float acc_offset_y = node->smoothed_acc_y - 512.0f;
                float acc_offset_z = static_cast<float>(wm_acc_z) - 512.0f;

                bool x_dominates = std::abs(acc_offset_x) > std::abs(acc_offset_y);
                float extended_x = acc_offset_x;
                float extended_y = acc_offset_y;

                float z_overflow_scalar = 1.85f;
                float extreme_tilt_threshold = 244.0f;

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

                if (g_mouse_cmd) {
                    if (node->fakerHandle == INVALID_HANDLE_VALUE) {
                        node->fakerHandle = AcquireFakerInputHandle(node->player_index.load());
                    }
                }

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

                    node->last_x1 = ir_x1; node->last_y1 = ir_y1;
                    node->last_x2 = ir_x2; node->last_y2 = ir_y2;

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
                            node->last_x1 = vis_x; node->last_y1 = vis_y;
                            node->last_x2 = vis_x - (node->offset_x1 * 2);
                            node->last_y2 = vis_y - (node->offset_y1 * 2);
                        }
                        else {
                            ir_x = static_cast<uint16_t>(std::clamp(static_cast<int>(vis_x) + node->offset_x2, 0, 1023));
                            ir_y = static_cast<uint16_t>(std::clamp(static_cast<int>(vis_y) + node->offset_y2, 0, 767));
                            node->last_x2 = vis_x; node->last_y2 = vis_y;
                            node->last_x1 = vis_x - (node->offset_x2 * 2);
                            node->last_y1 = vis_y - (node->offset_y2 * 2);
                        }
                    }
                    else {
                        ir_x = vis_x; ir_y = vis_y;
                    }
                    node->has_valid_dots = true;
                }
                else {
                    node->has_valid_dots = false;
                }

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

                if (g_mouse_cmd) {
                    double norm_x_val = 0.5;
                    double norm_y = 0.5;

                    if (ir_x < 1020 && ir_y < 1020) {
                        double raw_x = 1023.0 - static_cast<double>(ir_x);
                        double centered_x = (raw_x - 512.0) * 1.5;
                        double scaled_raw_x = std::max(0.0, std::min(1023.0, 512.0 + centered_x));
                        norm_x_val = scaled_raw_x / 1023.0;

                        double centered_y = (static_cast<double>(ir_y) - 384.0) * 1.5;
                        double scaled_raw_y = std::max(0.0, std::min(767.0, 384.0 + centered_y));
                        double y_min = g_sensor_bar_is_top ? 40.0 : 0.0;
                        double y_max = g_sensor_bar_is_top ? 767.0 : 727.0;

                        norm_y = std::clamp((scaled_raw_y - y_min) / (y_max - y_min), 0.0, 1.0);
                    }

                    USHORT abs_x = node->last_abs_x;
                    USHORT abs_y = node->last_abs_y;
                    if (node->has_valid_dots && ir_x < 1020 && ir_y < 1020) {
                        USHORT target_abs_x = static_cast<USHORT>(std::max(0.0, std::min(32767.0, norm_x_val * 32767.0)));
                        USHORT target_abs_y = static_cast<USHORT>(std::max(0.0, std::min(32767.0, norm_y * 32767.0)));
                        abs_x = static_cast<USHORT>((node->last_abs_x * 7 + target_abs_x * 3) / 10);
                        abs_y = static_cast<USHORT>((node->last_abs_y * 7 + target_abs_y * 3) / 10);
                        node->last_abs_x = abs_x;
                        node->last_abs_y = abs_y;
                    }

                    if (node->fakerHandle != INVALID_HANDLE_VALUE) {
                        BYTE mouse_buttons = 0, wheel = 0;
                        if (reportState.buttons.A())     mouse_buttons |= 0x01;
                        if (reportState.buttons.B())     mouse_buttons |= 0x02;
                        if (reportState.buttons.Home())  mouse_buttons |= 0x04;
                        if (reportState.buttons.Minus()) mouse_buttons |= 0x08;
                        if (reportState.buttons.Plus())  mouse_buttons |= 0x10;

                        if (extended_y > extreme_tilt_threshold)  mouse_buttons |= 0x08;
                        if (extended_y < -extreme_tilt_threshold) mouse_buttons |= 0x10;

                        if (reportState.buttons.Up())    wheel = 1;
                        if (reportState.buttons.Down())  wheel = (BYTE)-1;

                        if (node->has_valid_dots || mouse_buttons != node->last_mouse_buttons || wheel != 0) {
                            SendFakerInputAbsoluteMouse(node->fakerHandle, abs_x, abs_y, mouse_buttons, wheel);
                            node->last_mouse_buttons = mouse_buttons;
                        }
                    }

                    // Send heartbeat and battery data to C# so the UI stays updated
                    if (g_CSharpCallback != nullptr) {
                        WiimoteInteropState state = {};
                        state.playerIndex = node->player_index.load();
                        state.batteryLevel = reportState.battery;
                        g_CSharpCallback(state);
                    }
                }

                if (!g_mouse_cmd) {
                    std::uint16_t wButtons = DS4Btn::DPad_None;
                    std::uint8_t bSpecial = 0;

                    if (reportState.buttons.A())     wButtons |= DS4Btn::Cross;
                    if (reportState.buttons.B())     wButtons |= DS4Btn::Circle;
                    if (reportState.buttons.One())   wButtons |= DS4Btn::Square;
                    if (reportState.buttons.Two())   wButtons |= DS4Btn::Triangle;

                    if (reportState.buttons.Minus()) wButtons |= DS4Btn::Share;
                    if (reportState.buttons.Plus())  wButtons |= DS4Btn::Options;

                    if (current_home)                bSpecial |= DS4Btn::Special_PS;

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

                    // L3 / R3 are handled by C# AccelY thresholding

                    std::uint8_t rx = 128, ry = 128;
                    if (node->has_nunchuk) {
                        rx = nun_x; ry = 255 - nun_y;
                        if (nun_c) wButtons |= DS4Btn::L1;
                        if (nun_z) wButtons |= DS4Btn::R1;
                    }

                    std::int16_t raw_lx = 0, raw_ly = 0;

                    if (node->has_valid_dots && ir_x < 1020 && ir_y < 1020) {
                        int centered_x = 512 - static_cast<int>(ir_x);
                        int scaled_x = static_cast<int>(std::round((centered_x * 1.5 * 32767.0) / 512.0));
                        raw_lx = static_cast<SHORT>(std::max(-32768, std::min(scaled_x, 32767)));

                        int center_y_ref = g_sensor_bar_is_top ? (384 - 60) : (384 + 60);
                        int centered_y = center_y_ref - static_cast<int>(ir_y);
                        int scaled_y = static_cast<int>(std::round((centered_y * 1.5 * 32767.0) / 384.0));
                        raw_ly = static_cast<SHORT>(std::max(-32768, std::min(scaled_y, 32767)));

                        if (node->invert_x) raw_lx = -raw_lx;
                        if (node->invert_y) raw_ly = -raw_ly;
                    }

                    int ds4_lx_int = (raw_lx + 32768) / 256;
                    int ds4_ly_int = (32767 - raw_ly) / 256;

                    std::uint8_t lx = static_cast<std::uint8_t>(std::clamp(ds4_lx_int, 0, 255));
                    std::uint8_t ly = static_cast<std::uint8_t>(std::clamp(ds4_ly_int, 0, 255));

                    float norm_rx_axis = std::clamp(extended_x / 248.0f, -1.0f, 1.0f);
                    std::uint8_t rx_axis_val = static_cast<std::uint8_t>(128.0f + (norm_rx_axis * 127.0f));

                    float norm_ry_axis = std::clamp(extended_y / 248.0f, -1.0f, 1.0f);
                    std::uint8_t ry_axis_val = static_cast<std::uint8_t>(128.0f + (norm_ry_axis * 127.0f));

                    if (g_CSharpCallback != nullptr) {
                        WiimoteInteropState state;
                        state.playerIndex = node->player_index.load();
                        state.wButtons = wButtons;
                        state.bSpecial = bSpecial;
                        state.rxAxis = rx_axis_val;
                        state.ryAxis = ry_axis_val;
                        state.leftStickX = lx;
                        state.leftStickY = ly;
                        state.rightStickX = rx;
                        state.rightStickY = ry;

                        float accel_scalar = 32767.0f / 104.0f;
                        float gyro_scalar = 16.0f;
                        state.accelX = static_cast<int16_t>(std::clamp(acc_offset_x * accel_scalar, -32768.0f, 32767.0f));
                        state.accelY = static_cast<int16_t>(std::clamp(acc_offset_y * accel_scalar, -32768.0f, 32767.0f));
                        state.accelZ = static_cast<int16_t>(std::clamp(acc_offset_z * accel_scalar, -32768.0f, 32767.0f));
                        state.gyroPitch = static_cast<int16_t>(std::clamp(comp_gy * gyro_scalar, -32768.0f, 32767.0f));
                        state.gyroYaw = static_cast<int16_t>(std::clamp(comp_gx * gyro_scalar, -32768.0f, 32767.0f));
                        state.gyroRoll = static_cast<int16_t>(std::clamp(node->last_speed_roll * gyro_scalar, -32768.0f, 32767.0f));
                        state.batteryLevel = reportState.battery; // Pass battery level to C# callback

                        g_CSharpCallback(state);
                    }
                }

                bool current_wants_rumble = node->game_wants_rumble.load();

                if (current_wants_rumble != is_rumbling) {
                    is_rumbling = current_wants_rumble;
                    int p_idx = node->player_index.load();
                    uint8_t rumble_buf[2] = { 0x11, static_cast<uint8_t>((0x10 << (p_idx < 2 ? p_idx : 0)) | (is_rumbling ? 0x01 : 0x00)) };
                    WriteFile(node->devHandle, rumble_buf, sizeof(rumble_buf), &bytesWritten, NULL);
                }
            }
        }
        else {
            break;
        }
        Sleep(10);
    }

    if (node->devHandle != INVALID_HANDLE_VALUE) {
        int p_idx = node->player_index.load();
        uint8_t rumble_off[2] = { 0x11, static_cast<uint8_t>(0x10 << (p_idx < 2 ? p_idx : 0)) };
        WriteFile(node->devHandle, rumble_off, sizeof(rumble_off), &bytesWritten, NULL);
    }

    node->RemoveOutputDevices();
    node->is_active = false;
    node->is_streaming = false;
}

void DeviceEnumerationLoop() {
    char exePath[MAX_PATH];
    GetModuleFileNameA(NULL, exePath, MAX_PATH);
    std::string exeStr(exePath);
    std::string iniPath = exeStr.substr(0, exeStr.find_last_of("\\/")) + "\\calibration.ini";

    EnsureCalibrationFileExists(iniPath);

    while (g_running) {
        {
            std::lock_guard<std::mutex> lock(g_nodesMutex);
            for (auto it = g_active_nodes.begin(); it != g_active_nodes.end(); ) {
                if (!(*it)->is_active) {
                    if ((*it)->devHandle != INVALID_HANDLE_VALUE) CancelIoEx((*it)->devHandle, NULL);
                    if ((*it)->worker.joinable()) (*it)->worker.join();
                    (*it)->RemoveOutputDevices();
                    if ((*it)->devHandle != INVALID_HANDLE_VALUE) CloseHandle((*it)->devHandle);
                    it = g_active_nodes.erase(it);
                }
                else { ++it; }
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

                if (!detailData) { index++; continue; }

                detailData->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
                SP_DEVINFO_DATA devInfoData; devInfoData.cbSize = sizeof(SP_DEVINFO_DATA);

                if (SetupDiGetDeviceInterfaceDetailW(deviceInfoTable, &interfaceData, detailData, requiredLength, NULL, &devInfoData)) {
                    std::wstring currentPath = detailData->DevicePath;
                    std::lock_guard<std::mutex> lock(g_nodesMutex);
                    bool already_connected = false;
                    for (const auto& node : g_active_nodes) {
                        if (node->devicePath == currentPath && node->is_active) { already_connected = true; break; }
                    }

                    if (!already_connected && g_active_nodes.size() < 2) {
                        HANDLE hDev = CreateFileW(currentPath.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
                        if (hDev != INVALID_HANDLE_VALUE) {
                            char hwIdBuf[512] = { 0 };
                            SetupDiGetDeviceRegistryPropertyA(deviceInfoTable, &devInfoData, SPDRP_HARDWAREID, NULL, (PBYTE)hwIdBuf, sizeof(hwIdBuf), NULL);

                            char instanceIdBuf[512] = { 0 };
                            SetupDiGetDeviceInstanceIdA(deviceInfoTable, &devInfoData, instanceIdBuf, sizeof(instanceIdBuf), NULL);

                            auto newNode = std::make_unique<WiimoteNode>();
                            newNode->devicePath = currentPath;
                            newNode->hardware_id = ToUpper(hwIdBuf);
                            newNode->instance_id = instanceIdBuf;
                            newNode->devHandle = hDev;

                            bool slots[2] = { false };
                            for (const auto& node : g_active_nodes) if (node->player_index >= 0 && node->player_index < 2) slots[node->player_index] = true;
                            int new_index = 0; while (new_index < 2 && slots[new_index]) new_index++;

                            newNode->player_index = new_index;
                            newNode->is_active = true;
                            LoadCalibration(newNode.get(), iniPath);

                            newNode->worker = std::thread(WiimoteWorker, newNode.get());
                            g_active_nodes.push_back(std::move(newNode));
                        }
                    }
                }
                LocalFree(detailData); index++;
            }
            SetupDiDestroyDeviceInfoList(deviceInfoTable);
        }
        Sleep(1000);
    }
}

extern "C" {

    __declspec(dllexport) void __stdcall ConfigureWiimoteBridge(bool mouse, bool sensorTop, int invX, int invY, int inv1X, int inv1Y, int inv2X, int inv2Y) {
        g_mouse_cmd = mouse;
        g_sensor_bar_is_top = sensorTop;
        g_invX_arg = invX;
        g_invY_arg = invY;
        g_inv1X_arg = inv1X;
        g_inv1Y_arg = inv1Y;
        g_inv2X_arg = inv2X;
        g_inv2Y_arg = inv2Y;
    }

    __declspec(dllexport) void __stdcall StartWiimoteMonitor(WiimoteStateCallback callback) {
        if (g_running) return;
        g_CSharpCallback = callback;
        g_running = true;
        g_mainLoopThread = std::thread(DeviceEnumerationLoop);
    }

    __declspec(dllexport) void __stdcall StopWiimoteMonitor() {
        g_running = false;
        if (g_mainLoopThread.joinable()) g_mainLoopThread.join();

        std::lock_guard<std::mutex> lock(g_nodesMutex);
        for (auto& node : g_active_nodes) {
            node->is_active = false;

            if (node->devHandle != INVALID_HANDLE_VALUE) {
                CancelIoEx(node->devHandle, NULL);
                CloseHandle(node->devHandle);
                node->devHandle = INVALID_HANDLE_VALUE;
            }

            if (node->worker.joinable()) {
                node->worker.detach();
            }

            node->RemoveOutputDevices();
        }
        g_active_nodes.clear();
    }

    __declspec(dllexport) void __stdcall SetWiimoteRumble(int playerIndex, bool enableRumble) {
        std::lock_guard<std::mutex> lock(g_nodesMutex);
        for (auto& node : g_active_nodes) {
            if (node->player_index == playerIndex && node->is_active) {
                if (node->game_wants_rumble != enableRumble) {
                    node->game_wants_rumble = enableRumble;
                }
                break;
            }
        }
    }

    __declspec(dllexport) void __stdcall GetWiimoteConfig(int playerIndex, bool* invX, bool* invY, float* yaw, float* pitch, float* roll, float* sens, float* dz, char* hwIdOut, int hwIdMaxLength) {
        std::lock_guard<std::mutex> lock(g_nodesMutex);
        for (const auto& node : g_active_nodes) {
            if (node->player_index == playerIndex && node->is_active) {
                *invX = node->invert_x;
                *invY = node->invert_y;
                *yaw = node->yaw_offset;
                *pitch = node->pitch_offset;
                *roll = node->roll_offset;
                *sens = node->gyro_sensitivity;
                *dz = node->gyro_deadzone;
                if (hwIdOut && hwIdMaxLength > 0) {
                    strncpy_s(hwIdOut, hwIdMaxLength, node->hardware_id.c_str(), _TRUNCATE);
                }
                return;
            }
        }
        *invX = false;
        *invY = false;
        *yaw = 0.0f;
        *pitch = 0.0f;
        *roll = 0.0f;
        *sens = 0.0f;
        *dz = 0.0f;
        if (hwIdOut && hwIdMaxLength > 0) {
            hwIdOut[0] = 0;
        }
    }
}