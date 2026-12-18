/*
Filename: main.cpp (Compiled as WiimoteHIDBridgeCompanion.dll)
Updated with Complete Wiimote Speaker Hardware Initialization,
Yamaha ADPCM Output Report 0x18 Transmission, and 25% Stepped Volume Control

Revision notes (runtime mode switching + smoothness):
  * g_mouse_cmd and the bridge arguments are now atomics, so ConfigureWiimoteBridge()
    can be called while the monitor is running (Ctrl+Alt+M / Ctrl+Alt+G in the host).
  * Each worker detects a mode change and cleanly releases mouse buttons / closes the
    FakerInput handle when leaving mouse mode; FakerInput re-attach attempts are throttled.
  * Polling no longer uses Sleep(10). Workers poll every 4 ms on a high-resolution waitable
    timer and only process/emit a sample when the report actually changed (plus a 250 ms
    heartbeat), so filters run once per real report instead of once per poll.
  * Process-wide timer resolution is requested once and the Windows 11 "ignore timer
    resolution" throttling is opted out of, so it still works when the console is occluded.
  * Output reports (audio, LEDs, rumble, registers) go through a second handle so a slow
    Bluetooth WriteFile can no longer block the GET_STATE ioctl on a synchronous handle.
  * Audio pacing no longer busy-spins at TIME_CRITICAL priority.
  * Nunchuk presence detection also watches stick/buttons, not only the accelerometer.
  * StopWiimoteMonitor() joins worker threads instead of detaching them (use-after-free).
  * Device enumeration is skipped while both player slots are occupied.
*/

#define NOMINMAX
#include <windows.h>
#include <mmsystem.h>
#include <timeapi.h>
#include <setupapi.h>
#include <initguid.h>
#include <devguid.h>
#include <hidsdi.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <cstdarg>
#include <atomic>
#include <thread>
#include <vector>
#include <string>
#include <memory>
#include <mutex>
#include <queue>
#include <condition_variable>
#include <BluetoothAPIs.h>

#include "../WiimoteHIDBridge/Shared.h"
#include "../WiimoteHIDBridge/WiimoteData.h"
#include "../WiimoteHIDBridge/WiimoteInfo.h"   // IOCTL_WIIMOTE_GET_INFO (new driver; older drivers simply ignore it)

#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "hid.lib")
#pragma comment(lib, "Bthprops.lib")
#pragma comment(lib, "winmm.lib")

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

// DLL Entry Point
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
    uint8_t batteryLevel;
};
#pragma pack(pop)

typedef void(__stdcall* WiimoteStateCallback)(WiimoteInteropState state);

static WiimoteStateCallback g_CSharpCallback = nullptr;
static std::thread g_mainLoopThread;
static std::mutex g_nodesMutex;
static std::atomic<bool> g_running{ false };
static bool g_timerPeriodRaised = false;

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

// These are read by the worker threads and written by ConfigureWiimoteBridge() from the host
// (possibly at runtime when the user switches modes), so they must be atomic.
static std::atomic<bool> g_mouse_cmd{ false };
static std::atomic<bool> g_sensor_bar_is_top{ true };
static std::atomic<int> g_invX_arg{ -1 };
static std::atomic<int> g_invY_arg{ -1 };
static std::atomic<int> g_inv1X_arg{ -1 };
static std::atomic<int> g_inv1Y_arg{ -1 };
static std::atomic<int> g_inv2X_arg{ -1 };
static std::atomic<int> g_inv2Y_arg{ -1 };

// ============================================================================
// Diagnostic log (wiimote_bridge.log next to the executable; also OutputDebugString)
// ============================================================================
static std::mutex g_logMutex;
static std::string g_logPath;

static void LogMsg(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    std::string line = std::string("[WiimoteBridge] ") + buf + "\n";
    OutputDebugStringA(line.c_str());

    std::lock_guard<std::mutex> lk(g_logMutex);
    if (g_logPath.empty()) return;
    FILE* f = nullptr;
    if (fopen_s(&f, g_logPath.c_str(), "a") == 0 && f) {
        fprintf(f, "%llu ms  %s\n", static_cast<unsigned long long>(GetTickCount64()), buf);
        fclose(f);
    }
}

static std::string NarrowTail(const std::wstring& w, size_t maxLen = 70) {
    if (w.empty()) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), &s[0], n, nullptr, nullptr);
    return s.size() > maxLen ? "..." + s.substr(s.size() - maxLen) : s;
}

// ============================================================================
// Tuning constants
// ============================================================================
// Poll interval for the GET_STATE ioctl. Wiimotes send ~100 reports/s; polling at 4 ms
// (250 Hz) guarantees we pick up each report within 4 ms and avoids the beat/aliasing you
// get when polling at ~10 ms against a 10 ms report period.
static constexpr int      kPollIntervalUs = 4000;
// Re-emit an unchanged sample at least this often (keeps the host's "connected" timeout alive).
static constexpr ULONGLONG kHeartbeatMs = 250;
// Try to attach FakerInput at most this often while in mouse mode and no handle is held.
static constexpr ULONGLONG kFakerRetryMs = 2000;
// NOTE: the separate output-report handle is now an option in calibration.ini ([Global]
// separate_write_handle=0 to turn it off) and defaults to ON. With it off, all I/O uses the single original handle.

// ============================================================================
// High-resolution sleeping
// ============================================================================
class HighResTimer {
public:
    HighResTimer() {
        m_timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    }
    ~HighResTimer() {
        if (m_timer) CloseHandle(m_timer);
    }
    HighResTimer(const HighResTimer&) = delete;
    HighResTimer& operator=(const HighResTimer&) = delete;

    void SleepUntil(const std::chrono::steady_clock::time_point& target) {
        auto now = std::chrono::steady_clock::now();
        if (now >= target) return;
        auto us = std::chrono::duration_cast<std::chrono::microseconds>(target - now).count();
        if (m_timer) {
            LARGE_INTEGER due;
            due.QuadPart = -static_cast<LONGLONG>(us) * 10; // relative, 100 ns units
            if (SetWaitableTimer(m_timer, &due, 0, nullptr, nullptr, FALSE)) {
                WaitForSingleObject(m_timer, INFINITE);
                return;
            }
        }
        Sleep(static_cast<DWORD>((us + 999) / 1000)); // fallback
    }

private:
    HANDLE m_timer = nullptr;
};

// Opt this process out of Windows 10/11 power throttling that can silently coarsen timers
// (notably when the process only owns an occluded/minimized console window).
static void DisableProcessTimerThrottling() {
    struct PowerThrottlingState { ULONG Version; ULONG ControlMask; ULONG StateMask; };
    PowerThrottlingState state{};
    state.Version = 1;                 // PROCESS_POWER_THROTTLING_CURRENT_VERSION
    state.ControlMask = 0x1 | 0x4;     // EXECUTION_SPEED | IGNORE_TIMER_RESOLUTION
    state.StateMask = 0;               // 0 = do NOT throttle
    SetProcessInformation(GetCurrentProcess(), static_cast<PROCESS_INFORMATION_CLASS>(4) /* ProcessPowerThrottling */,
        &state, sizeof(state));
}

struct WiimoteNode {
    std::wstring devicePath;
    std::string hardware_id;
    std::string instance_id;
    HANDLE devHandle = INVALID_HANDLE_VALUE;      // state reads (GET_STATE ioctl)
    HANDLE writeHandle = INVALID_HANDLE_VALUE;    // output reports (falls back to devHandle)
    HANDLE fakerHandle = INVALID_HANDLE_VALUE;

    std::atomic<bool> game_wants_rumble{ false };
    std::atomic<int> exit_reason{ 0 };      // 0 = normal, 1 = definitive device error, 2 = ioctl failed past grace period
    std::atomic<DWORD> exit_error{ 0 };
    std::atomic<long long> connected_since{ 0 };   // driver's connection timestamp (0 = unknown / old driver)
    std::atomic<bool> live_unclaimed{ false };      // sending live data but has no player slot yet

    // Mouse mode: button mask / vertical wheel supplied by the host from its calibration.ini bindings
    std::atomic<uint8_t> ext_mouse_buttons{ 0 };
    std::atomic<int8_t> ext_wheel{ 0 };
    std::atomic<ULONGLONG> last_rumble_update_time{ 0 };

    std::atomic<bool> is_active{ false };
    std::atomic<bool> is_streaming{ false };
    std::atomic<uint64_t> reports_received{ 0 };
    std::atomic<int> player_index{ -1 };
    std::thread worker;

    // ========================================================================
    // Wiimote Speaker & Audio Streaming Subsystem
    // ========================================================================
    std::atomic<bool> speaker_initialized{ false };
    std::atomic<bool> speaker_ready{ false };
    std::atomic<bool> speaker_muted{ false };
    std::atomic<uint8_t> speaker_volume{ 0xFF }; // Max 0xFF

    std::mutex devWriteMutex;
    std::mutex audioMutex;
    std::condition_variable audioCv;
    std::queue<std::vector<uint8_t>> audioQueue;
    std::thread audioThread;
    std::atomic<bool> audioRunning{ false };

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
    uint8_t last_lx = 128, last_ly = 128;
    BYTE last_mouse_buttons = 0;
    ULONGLONG last_attach_attempt_time = 0;

    ~WiimoteNode() {
        StopAudioThread();
        RemoveOutputDevices();
        CloseDeviceHandles();
    }

    HANDLE WriteHandle() const {
        return (writeHandle != INVALID_HANDLE_VALUE) ? writeHandle : devHandle;
    }

    void StopAudioThread() {
        audioRunning = false;
        audioCv.notify_all();
        if (audioThread.joinable()) {
            audioThread.join();
        }
    }

    void RemoveOutputDevices() {
        if (fakerHandle != INVALID_HANDLE_VALUE) {
            CloseHandle(fakerHandle);
            fakerHandle = INVALID_HANDLE_VALUE;
        }
    }

    void CancelPendingIo() {
        if (devHandle != INVALID_HANDLE_VALUE) CancelIoEx(devHandle, NULL);
        if (writeHandle != INVALID_HANDLE_VALUE) CancelIoEx(writeHandle, NULL);
    }

    void CloseDeviceHandles() {
        if (writeHandle != INVALID_HANDLE_VALUE) {
            CloseHandle(writeHandle);
            writeHandle = INVALID_HANDLE_VALUE;
        }
        if (devHandle != INVALID_HANDLE_VALUE) {
            CloseHandle(devHandle);
            devHandle = INVALID_HANDLE_VALUE;
        }
    }
};

static std::vector<std::unique_ptr<WiimoteNode>> g_active_nodes;
static std::atomic<WiimoteNode*> g_player_nodes[2]{ nullptr, nullptr };
static std::string g_iniPath;

// ----------------------------------------------------------------------------
// Player slot bookkeeping (lives only for the current run; cleared by StartWiimoteMonitor)
//
// A Wiimote is given a player slot the moment it first sends LIVE data in this run, not when its device
// node appears. That makes slot order follow the order in which Wiimotes actually connect, no matter how
// Windows happens to enumerate the devices. Once a Wiimote has a slot it keeps it while the program runs,
// so a Wiimote that drops and reconnects returns to the same player.
// ----------------------------------------------------------------------------
struct SlotRecord {
    std::wstring path;
    std::string instanceId;
    int slot = -1;
};
static std::vector<SlotRecord> g_slotRecords;   // protected by g_nodesMutex

static bool SameWiimote(const SlotRecord& r, const std::wstring& path, const std::string& instanceId) {
    return r.path == path || (!instanceId.empty() && r.instanceId == instanceId);
}

static SlotRecord* FindSlotRecord(const std::wstring& path, const std::string& instanceId) {
    for (auto& r : g_slotRecords) if (SameWiimote(r, path, instanceId)) return &r;
    return nullptr;
}

static SlotRecord& GetSlotRecord(const std::wstring& path, const std::string& instanceId) {
    if (SlotRecord* r = FindSlotRecord(path, instanceId)) return *r;
    SlotRecord rec;
    rec.path = path;
    rec.instanceId = instanceId;
    g_slotRecords.push_back(std::move(rec));
    return g_slotRecords.back();
}

// Helper to write Wiimote memory registers via Report 0x16 with mutex synchronization
static bool WriteWiimoteRegister(WiimoteNode* node, uint32_t address, const uint8_t* data, uint8_t size, bool rumble = false) {
    if (!node || node->devHandle == INVALID_HANDLE_VALUE || size > 16) return false;

    // Report 0x16: [0x16] [flags: 0x04 | rumble] [addr2] [addr1] [addr0] [size] [data 1..16]
    uint8_t buffer[23] = { 0 };
    buffer[0] = 0x16;
    buffer[1] = 0x04 | (rumble ? 0x01 : 0x00);
    buffer[2] = static_cast<uint8_t>((address >> 16) & 0xFF);
    buffer[3] = static_cast<uint8_t>((address >> 8) & 0xFF);
    buffer[4] = static_cast<uint8_t>(address & 0xFF);
    buffer[5] = size;

    if (data && size > 0) {
        memcpy(&buffer[6], data, size);
    }

    DWORD written = 0;
    std::lock_guard<std::mutex> lock(node->devWriteMutex);
    return WriteFile(node->WriteHandle(), buffer, sizeof(buffer), &written, NULL) && (written > 0);
}

// Full Wiimote Speaker Hardware Initialization Routine (Atomic execution without audio packet collisions)
static bool InitializeWiimoteSpeakerHardware(WiimoteNode* node) {
    if (!node || node->devHandle == INVALID_HANDLE_VALUE) return false;

    node->speaker_ready = false;
    node->speaker_initialized = false;

    HANDLE hDev = node->WriteHandle();
    DWORD written = 0;
    bool rumble = node->game_wants_rumble.load();

    {
        std::lock_guard<std::mutex> lock(node->devWriteMutex);
        // Step 1: Enable Speaker in Controller (Report 0x14: Bit 2 = 0x04)
        uint8_t rpt14[2] = { 0x14, static_cast<uint8_t>(0x04 | (rumble ? 0x01 : 0x00)) };
        WriteFile(hDev, rpt14, sizeof(rpt14), &written, NULL);
    }
    Sleep(40);

    {
        std::lock_guard<std::mutex> lock(node->devWriteMutex);
        // Step 2: Mute Speaker (Report 0x19: Bit 2 = 0x04)
        uint8_t rpt19_mute[2] = { 0x19, static_cast<uint8_t>(0x04 | (rumble ? 0x01 : 0x00)) };
        WriteFile(hDev, rpt19_mute, sizeof(rpt19_mute), &written, NULL);
    }
    Sleep(40);

    // Step 3: Write 0x01 to Sound Register 0xA20009 (Enable sound clock)
    uint8_t val01 = 0x01;
    WriteWiimoteRegister(node, 0xA20009, &val01, 1, rumble);
    Sleep(40);

    // Step 4: Write 0x08 to Sound Register 0xA20001 (Initialize sound logic)
    uint8_t val08 = 0x08;
    WriteWiimoteRegister(node, 0xA20001, &val08, 1, rumble);
    Sleep(40);

    // Step 5: Write 7-byte Sound Configuration to 0xA20001
    // Divisor for 3000Hz is 4000 (0x0FA0): 12,000,000 / 4000 = 3000 Hz exact.
    uint8_t soundConfig[7] = {
        0x00,                         // Format: 0x00 = Yamaha 4-bit ADPCM (0x40 = 8-bit PCM)
        0x00,                         // Unk 1
        0xA0,                         // Sample rate divisor low byte (3000 Hz LSB: 0xA0)
        0x0F,                         // Sample rate divisor high byte (3000 Hz MSB: 0x0F)
        0xFF,                         // Full hardware analog gain (0xFF)
        0x00,                         // Unk 5
        0x00                          // Unk 6
    };
    WriteWiimoteRegister(node, 0xA20001, soundConfig, sizeof(soundConfig), rumble);
    Sleep(40);

    // Step 6: Write 0x01 to Sound Register 0xA20008 (Commit & start sound playback)
    WriteWiimoteRegister(node, 0xA20008, &val01, 1, rumble);
    Sleep(40);

    // Step 7: Ensure Speaker starts MUTED until actual audio playback begins
    // This shuts off the hardware class-D amp, completely preventing idle hiss, RF buzz, and static popping
    {
        std::lock_guard<std::mutex> lock(node->devWriteMutex);
        uint8_t rpt19_mute[2] = { 0x19, static_cast<uint8_t>(0x04 | (rumble ? 0x01 : 0x00)) };
        WriteFile(hDev, rpt19_mute, sizeof(rpt19_mute), &written, NULL);
    }
    Sleep(20);

    node->speaker_initialized = true;
    node->speaker_muted = true;
    node->speaker_ready = true;
    return true;
}

// Generates and streams a hardware test beep tone directly to the Wiimote speaker
static void ExecuteDebugBeep(WiimoteNode* node, int durationMs) {
    if (!node || node->devHandle == INVALID_HANDLE_VALUE) return;

    // 1. Force complete hardware speaker re-initialization
    InitializeWiimoteSpeakerHardware(node);

    // 2. Set hardware volume register 0xA20005 to full 0xFF
    uint8_t maxVol = 0xFF;
    WriteWiimoteRegister(node, 0xA20005, &maxVol, 1);

    // 3. Send explicit unmute report 0x19 0x00
    uint8_t rpt19_unmute[2] = { 0x19, 0x00 };
    DWORD written = 0;
    {
        std::lock_guard<std::mutex> lock(node->devWriteMutex);
        WriteFile(node->WriteHandle(), rpt19_unmute, sizeof(rpt19_unmute), &written, NULL);
    }

    // 4. Stream 750Hz square wave ADPCM packets at 13.33ms pacing
    std::thread([node, durationMs]() {
        int totalPackets = (durationMs * 3000) / (40 * 1000); // 500ms = ~37 packets
        if (totalPackets < 20) totalPackets = 20;

        for (int p = 0; p < totalPackets && node->is_active; p++) {
            uint8_t reportBuf[22] = { 0 };
            reportBuf[0] = 0x18;
            reportBuf[1] = 20 << 3; // 20 bytes data

            // 750Hz full-scale maximum-power square wave for Yamaha ADPCM DAC
            // 0x77 = two consecutive +7 positive delta steps (pushes predictor to +32767 peak)
            // 0xFF = two consecutive -7 negative delta steps (pushes predictor to -32768 peak)
            for (int b = 0; b < 20; b++) {
                reportBuf[2 + b] = (b % 2 == 0) ? 0x77 : 0xFF;
            }

            DWORD bytesWritten = 0;
            {
                std::lock_guard<std::mutex> devLock(node->devWriteMutex);
                WriteFile(node->WriteHandle(), reportBuf, sizeof(reportBuf), &bytesWritten, NULL);
            }

            std::this_thread::sleep_for(std::chrono::microseconds(13333));
        }
        }).detach();
}

// High-resolution sleep to an absolute time point. Uses a per-thread high-resolution waitable
// timer instead of the old yield()-spin, which burned CPU at TIME_CRITICAL priority and could
// starve the normal-priority polling threads.
static void PreciseSleepUntil(const std::chrono::steady_clock::time_point& targetTime) {
    thread_local HighResTimer timer;
    timer.SleepUntil(targetTime);
}

// Background Audio Streaming Worker (Dolphin-style adaptive rate pacing & hardware auto-mute)
static void WiimoteAudioWorker(WiimoteNode* node) {
    // HIGHEST (not TIME_CRITICAL): important enough for steady pacing, but must never starve
    // the input polling threads. Timer resolution is raised process-wide in StartWiimoteMonitor.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

    auto targetTime = std::chrono::steady_clock::now();
    uint64_t lastDataReceivedTick = 0;
    bool isStreamActive = false;

    while (node->audioRunning && node->is_active) {
        std::vector<uint8_t> packet;
        size_t qSize = 0;

        {
            std::unique_lock<std::mutex> lock(node->audioMutex);

            // If stream is active, wait up to 20ms for the next chunk; otherwise sleep until signaled
            if (isStreamActive) {
                node->audioCv.wait_for(lock, std::chrono::milliseconds(20), [node] {
                    return !node->audioQueue.empty() || !node->audioRunning || !node->is_active;
                    });
            }
            else {
                // When idle, wait until first packet arrives
                node->audioCv.wait(lock, [node] {
                    return !node->audioQueue.empty() || !node->audioRunning || !node->is_active;
                    });

                if (!node->audioRunning || !node->is_active) break;

                // Pre-buffer grace period (up to 30ms): allow 2-3 packets (~40ms) to accumulate in queue
                // so we don't immediately starve on packet #2 due to WASAPI capture interval jitter
                node->audioCv.wait_for(lock, std::chrono::milliseconds(30), [node] {
                    return node->audioQueue.size() >= 3 || !node->audioRunning || !node->is_active;
                    });

                // Establish target timing anchor starting immediately
                targetTime = std::chrono::steady_clock::now();
            }

            if (!node->audioRunning || !node->is_active) break;

            qSize = node->audioQueue.size();

            if (qSize > 0) {
                packet = std::move(node->audioQueue.front());
                node->audioQueue.pop();
                lastDataReceivedTick = GetTickCount64();
                isStreamActive = true;
            }
            else if (isStreamActive) {
                uint64_t elapsed = GetTickCount64() - lastDataReceivedTick;
                if (elapsed < 1500) {
                    // Send legitimate Yamaha ADPCM silence (0x08 = alternating +1/-1 zero differential)
                    // NOT 0x00 which causes DC-offset positive rail saturation and popping
                    packet.resize(20, 0x08);
                }
                else {
                    // Idle for >= 1500ms: close stream and transition to hardware mute
                    isStreamActive = false;
                }
            }
        }

        if (node->devHandle != INVALID_HANDLE_VALUE && node->speaker_ready.load()) {
            bool rumble = node->game_wants_rumble.load();
            HANDLE hOut = node->WriteHandle();

            if (!packet.empty()) {
                // If hardware is currently muted, unmute it cleanly before streaming
                if (node->speaker_muted.load()) {
                    uint8_t rpt19_unmute[2] = { 0x19, static_cast<uint8_t>(rumble ? 0x01 : 0x00) };
                    DWORD written = 0;
                    {
                        std::lock_guard<std::mutex> lock(node->devWriteMutex);
                        WriteFile(hOut, rpt19_unmute, sizeof(rpt19_unmute), &written, NULL);
                    }
                    node->speaker_muted.store(false);

                    // Pre-fill 1 clean silence packet to warm up the DAC clock cleanly before active audio
                    uint8_t warmBuf[22] = { 0 };
                    warmBuf[0] = 0x18;
                    warmBuf[1] = (20 << 3) | (rumble ? 0x01 : 0x00);
                    memset(&warmBuf[2], 0x08, 20);
                    {
                        std::lock_guard<std::mutex> lock(node->devWriteMutex);
                        WriteFile(hOut, warmBuf, sizeof(warmBuf), &written, NULL);
                    }
                    targetTime = std::chrono::steady_clock::now() + std::chrono::microseconds(13333);
                }

                // Dolphin Pacing Pattern: Sleep to the designated target timestamp BEFORE dispatching
                PreciseSleepUntil(targetTime);

                // Output Report 0x18: [0x18] [(length << 3) | rumble] [sample data 20 bytes]
                uint8_t reportBuf[22] = { 0 };
                uint8_t dataLen = static_cast<uint8_t>(std::min<size_t>(packet.size(), 20));

                reportBuf[0] = 0x18;
                reportBuf[1] = (dataLen << 3) | (rumble ? 0x01 : 0x00);
                memcpy(&reportBuf[2], packet.data(), dataLen);

                DWORD written = 0;
                {
                    std::lock_guard<std::mutex> lock(node->devWriteMutex);
                    WriteFile(hOut, reportBuf, sizeof(reportBuf), &written, NULL);
                }

                // Adaptive Rate Pacing (Dolphin-inspired clock synchronization):
                // Target is 13333 us (13.333ms per 40 samples @ 3000Hz).
                int64_t intervalUs = 13333;
                if (qSize > 6) {
                    intervalUs = 12500; // Buffer climbing: accelerate delivery by ~6%
                }
                else if (qSize < 2) {
                    intervalUs = 14000; // Buffer shallow: decelerate delivery by ~5%
                }

                auto now = std::chrono::steady_clock::now();
                targetTime += std::chrono::microseconds(intervalUs);

                // Anti-burst clamp: If WriteFile blocked over Bluetooth HID or OS descheduled thread,
                // NEVER fire packets back-to-back with 0ms spacing. Guarantee at least 11.5ms spacing
                // to allow incoming motion reports and prevent Bluetooth baseband packet congestion.
                if (targetTime < now) {
                    targetTime = now + std::chrono::microseconds(11500);
                }
            }
            else if (!isStreamActive && !node->speaker_muted.load()) {
                // End of playback: Send 1 graceful zero-decay packet, then hardware mute the amplifier
                uint8_t reportBuf[22] = { 0 };
                reportBuf[0] = 0x18;
                reportBuf[1] = (20 << 3) | (rumble ? 0x01 : 0x00);
                memset(&reportBuf[2], 0x08, 20);

                DWORD written = 0;
                {
                    std::lock_guard<std::mutex> lock(node->devWriteMutex);
                    WriteFile(hOut, reportBuf, sizeof(reportBuf), &written, NULL);
                }
                PreciseSleepUntil(std::chrono::steady_clock::now() + std::chrono::milliseconds(13));

                // Send Report 0x19 0x04 (Mute amp to eliminate all idle static/hiss/DC clicks)
                uint8_t rpt19_mute[2] = { 0x19, static_cast<uint8_t>(0x04 | (rumble ? 0x01 : 0x00)) };
                {
                    std::lock_guard<std::mutex> lock(node->devWriteMutex);
                    WriteFile(hOut, rpt19_mute, sizeof(rpt19_mute), &written, NULL);
                }
                node->speaker_muted.store(true);
            }
        }
        else {
            targetTime = std::chrono::steady_clock::now();
        }
    }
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
            WritePrivateProfileStringA(sec, "use_audio", "1", iniPath.c_str());
            WritePrivateProfileStringA(sec, "yaw_offset", "0.0", iniPath.c_str());
            WritePrivateProfileStringA(sec, "pitch_offset", "0.0", iniPath.c_str());
            WritePrivateProfileStringA(sec, "roll_offset", "0.0", iniPath.c_str());
            WritePrivateProfileStringA(sec, "gyro_sensitivity", "1.0", iniPath.c_str());
            WritePrivateProfileStringA(sec, "gyro_deadzone", "1.0", iniPath.c_str());
            WritePrivateProfileStringA(sec, "inv_x", "0", iniPath.c_str());
            WritePrivateProfileStringA(sec, "inv_y", "0", iniPath.c_str());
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
        GetPrivateProfileStringA(sec.c_str(), "inv_x", "__NOTSET__", valBuf, sizeof(valBuf), iniPath.c_str());
        if (std::string(valBuf) == "__NOTSET__") {
            GetPrivateProfileStringA(sec.c_str(), "invert_x", "__NOTSET__", valBuf, sizeof(valBuf), iniPath.c_str());
        }
        if (std::string(valBuf) != "__NOTSET__") { node->invert_x = (atoi(valBuf) != 0); found_invx = true; break; }
    }
    if (!found_invx) node->invert_x = false;

    bool found_invy = false;
    for (const auto& sec : sectionsToTry) {
        GetPrivateProfileStringA(sec.c_str(), "inv_y", "__NOTSET__", valBuf, sizeof(valBuf), iniPath.c_str());
        if (std::string(valBuf) == "__NOTSET__") {
            GetPrivateProfileStringA(sec.c_str(), "invert_y", "__NOTSET__", valBuf, sizeof(valBuf), iniPath.c_str());
        }
        if (std::string(valBuf) != "__NOTSET__") { node->invert_y = (atoi(valBuf) != 0); found_invy = true; break; }
    }
    if (!found_invy) node->invert_y = false;

    int pIdx = node->player_index.load();
    if (pIdx == 0) {
        if (g_inv1X_arg != -1) node->invert_x = (g_inv1X_arg == 1);
        if (g_inv1Y_arg != -1) node->invert_y = (g_inv1Y_arg == 1);
    }
    else if (pIdx == 1) {
        if (g_inv2X_arg != -1) node->invert_x = (g_inv2X_arg == 1);
        if (g_inv2Y_arg != -1) node->invert_y = (g_inv2Y_arg == 1);
    }

    if (g_invX_arg != -1) node->invert_x = (g_invX_arg == 1);
    if (g_invY_arg != -1) node->invert_y = (g_invY_arg == 1);

    // NOTE: the old "if (g_mouse_cmd) { invert_x = invert_y = false; }" block was removed.
    // It baked the *start-up* mode into the node, so after a runtime switch back to gamepad the
    // invert flags stayed forced to false. The invert flags are only consumed in the gamepad
    // branch, so there is no need to clear them in mouse mode.
}

// Tells the host this Wiimote has nothing pressed: buttons released, D-pad centred, all sticks/axes centred
// (including the nunchuk), motion zeroed. Flagged with bSpecial bit 7 so the host doesn't mistake it for a
// live data packet when judging whether the Wiimote is still connected.
static void EmitNeutralState(WiimoteNode* node) {
    if (!node) return;

    node->last_lx = 128;
    node->last_ly = 128;
    node->has_nunchuk = false;
    node->has_valid_dots = false;
    node->smoothed_acc_x = 512.0f;
    node->smoothed_acc_y = 512.0f;
    node->last_speed_yaw = 0.0f;
    node->last_speed_pitch = 0.0f;
    node->last_speed_roll = 0.0f;

    if (g_CSharpCallback == nullptr) return;
    if (node->player_index.load() < 0) return;   // never got a slot, nothing to release on the host

    WiimoteInteropState s = {};
    s.playerIndex = node->player_index.load();
    s.wButtons = DS4Btn::DPad_None;
    s.bSpecial = 0x80;
    s.rxAxis = 128;
    s.ryAxis = 128;
    s.leftStickX = 128;
    s.leftStickY = 128;
    s.rightStickX = 128;
    s.rightStickY = 128;
    s.batteryLevel = node->lastReport.battery;
    g_CSharpCallback(s);
}

// Gives this Wiimote a player slot the first time it sends live data. Returns false if no slot is available.
//  1. A Wiimote that already had a slot this run gets it back if it is free.
//  2. Otherwise it takes a free slot that is not being held for another Wiimote that dropped.
//  3. If every free slot is held for a Wiimote that dropped, it takes one of them (the dropped one loses it).
static bool ClaimPlayerSlot(WiimoteNode* node) {
    int slot = -1;
    {
        std::lock_guard<std::mutex> lock(g_nodesMutex);

        // If another Wiimote that is also waiting for a slot connected EARLIER (per the driver's timestamp),
        // let it go first so slots follow the real connection order.
        const long long mySince = node->connected_since.load();
        if (mySince != 0) {
            for (const auto& n : g_active_nodes) {
                if (n.get() == node) continue;
                const long long theirs = n->connected_since.load();
                if (n->player_index.load() < 0 && n->live_unclaimed.load() && theirs != 0 && theirs < mySince) return false;
            }
        }

        bool used[2] = { false, false };
        for (const auto& n : g_active_nodes) {
            int pi = n->player_index.load();
            if (pi >= 0 && pi < 2) used[pi] = true;
        }

        if (const SlotRecord* mine = FindSlotRecord(node->devicePath, node->instance_id)) {
            if (mine->slot >= 0 && mine->slot < 2 && !used[mine->slot]) slot = mine->slot;
        }

        if (slot < 0) {
            bool reserved[2] = { false, false };
            for (const auto& r : g_slotRecords) {
                if (!SameWiimote(r, node->devicePath, node->instance_id) && r.slot >= 0 && r.slot < 2) reserved[r.slot] = true;
            }
            for (int s = 0; s < 2; s++) {
                if (!used[s] && !reserved[s]) { slot = s; break; }
            }
            if (slot < 0) {
                for (int s = 0; s < 2; s++) {
                    if (!used[s]) {
                        slot = s;
                        for (auto& r : g_slotRecords) {
                            if (!SameWiimote(r, node->devicePath, node->instance_id) && r.slot == s) r.slot = -1;
                        }
                        break;
                    }
                }
            }
        }

        if (slot < 0) return false;

        GetSlotRecord(node->devicePath, node->instance_id).slot = slot;
        node->player_index = slot;
        g_player_nodes[slot].store(node, std::memory_order_release);
    }

    LoadCalibration(node, g_iniPath);   // per-player calibration sections need the slot number
    LogMsg("Player %d assigned (first live data), device=%s", slot + 1, NarrowTail(node->devicePath).c_str());
    return true;
}

void WiimoteWorker(WiimoteNode* node) {
    // Input polling must never be starved by the audio threads or the host UI.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);

    DWORD bytesReturned = 0;
    DeviceIoControl(node->devHandle, IOCTL_WIIMOTE_INITIALIZE, NULL, 0, NULL, 0, &bytesReturned, NULL);

    DWORD bytesWritten = 0;
    uint8_t init_rpt[3] = { 0x12, 0x04, 0x37 };
    WriteFile(node->WriteHandle(), init_rpt, sizeof(init_rpt), &bytesWritten, NULL);
    Sleep(100);

    // Request initial Status Report (0x15) to query battery level
    uint8_t status_req[2] = { 0x15, 0x00 };
    WriteFile(node->WriteHandle(), status_req, sizeof(status_req), &bytesWritten, NULL);
    Sleep(100);

    // Start Dedicated Audio Output Worker Thread
    node->audioRunning = true;
    node->audioThread = std::thread(WiimoteAudioWorker, node);

    // Initialize Wiimote Speaker Hardware
    InitializeWiimoteSpeakerHardware(node);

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
    uint8_t last_nun_sx = 0xFF, last_nun_sy = 0xFF, last_nun_btn = 0xFF;
    ULONGLONG last_nun_change_time = GetTickCount64();
    ULONGLONG last_report_change_tick = GetTickCount64();
    uint64_t last_seen_reports = 0;

    // Pacing / change-detection state
    HighResTimer pollTimer;
    auto nextPoll = std::chrono::steady_clock::now();
    bool prev_mouse_mode = g_mouse_cmd.load();
    bool force_emit = true;
    ULONGLONG last_emit_tick = 0;
    ULONGLONG last_status_query_tick = GetTickCount64();
    bool device_gone = false;
    bool sent_neutral = false;
    bool info_queried = false;
    ULONGLONG live_first_tick = 0;

    while (node->is_active) {
        // ---- Pace the loop on an absolute schedule (no drift, no Sleep(10) quantization) ----
        pollTimer.SleepUntil(nextPoll);
        {
            auto nowT = std::chrono::steady_clock::now();
            nextPoll += std::chrono::microseconds(kPollIntervalUs);
            if (nextPoll < nowT) nextPoll = nowT + std::chrono::microseconds(kPollIntervalUs);
        }

        // Snapshot the mode once per iteration so a runtime switch can't flip it mid-iteration
        const bool mouseMode = g_mouse_cmd.load();

        // ---- Handle runtime mode switches ----
        if (mouseMode != prev_mouse_mode) {
            if (prev_mouse_mode) {
                // Leaving mouse mode: release any held button and give the FakerInput device back
                if (node->fakerHandle != INVALID_HANDLE_VALUE && node->last_mouse_buttons != 0) {
                    SendFakerInputAbsoluteMouse(node->fakerHandle, node->last_abs_x, node->last_abs_y, 0, 0);
                }
                node->last_mouse_buttons = 0;
                node->ext_mouse_buttons = 0;
                node->ext_wheel = 0;
                node->RemoveOutputDevices();
            }
            else {
                // Entering mouse mode: attach immediately, start from a clean button state
                node->last_mouse_buttons = 0;
                node->last_attach_attempt_time = 0;
            }
            prev_mouse_mode = mouseMode;
            force_emit = true;
        }

        InputReport37 reportState;

        if (DeviceIoControl(node->devHandle, IOCTL_WIIMOTE_GET_STATE, NULL, 0, &reportState, sizeof(reportState), &bytesReturned, NULL)) {
            if (bytesReturned >= sizeof(InputReport37)) {
                if (node->reports_received > last_seen_reports) {
                    last_seen_reports = node->reports_received.load();
                    last_report_change_tick = GetTickCount64();
                }
                else if ((GetTickCount64() - last_report_change_tick) > 2000) {
                    DeviceIoControl(node->devHandle, IOCTL_WIIMOTE_INITIALIZE, NULL, 0, NULL, 0, &bytesReturned, NULL);
                    {
                        std::lock_guard<std::mutex> devLock(node->devWriteMutex);
                        WriteFile(node->WriteHandle(), init_rpt, sizeof(init_rpt), &bytesWritten, NULL);
                    }
                    current_p_idx = -1;
                    last_report_change_tick = GetTickCount64();
                }

                node->reports_received++;

                // Did the driver hand us a new report since the last poll?
                const bool report_changed = (memcmp(&reportState, &node->lastReport, sizeof(reportState)) != 0);
                node->lastReport = reportState;

                // Query battery/status periodically (every ~10s), but only when speaker is idle/muted
                // to prevent injecting report collisions during active audio streaming
                {
                    ULONGLONG nowTick = GetTickCount64();
                    if ((nowTick - last_status_query_tick) >= 10000 && node->speaker_muted.load()) {
                        last_status_query_tick = nowTick;
                        uint8_t req[2] = { 0x15, 0x00 };
                        std::lock_guard<std::mutex> devLock(node->devWriteMutex);
                        WriteFile(node->WriteHandle(), req, sizeof(req), &bytesWritten, NULL);
                    }
                }

                if (reportState.buttons.hex == 0 && reportState.accel_x_msb == 0 && reportState.accel_y_msb == 0 && reportState.accel_z_msb == 0) {
                    if (was_connected && !sent_neutral) {
                        EmitNeutralState(node);
                        sent_neutral = true;
                    }
                    was_connected = false;
                    info_queried = false;
                    node->live_unclaimed = false;
                    node->is_streaming = false;
                    current_p_idx = -1;

                    if (mouseMode && node->last_mouse_buttons != 0) {
                        SendFakerInputAbsoluteMouse(node->fakerHandle, node->last_abs_x, node->last_abs_y, 0, 0);
                        node->last_mouse_buttons = 0;
                    }
                    continue;
                }

                if (!was_connected) {
                    was_connected = true;
                    current_p_idx = -1;
                    force_emit = true;
                }

                node->is_streaming = true;

                // First live data from this Wiimote: claim a player slot (no slot available -> keep waiting)
                if (node->player_index.load() < 0) {
                    if (!info_queried) {
                        // Ask the driver when this Wiimote connected (old drivers fail the call -> 0 = no ordering info)
                        info_queried = true;
                        live_first_tick = GetTickCount64();
                        WIIMOTE_BRIDGE_INFO info = {};
                        DWORD got = 0;
                        if (DeviceIoControl(node->devHandle, IOCTL_WIIMOTE_GET_INFO, NULL, 0, &info, sizeof(info), &got, NULL) &&
                            got >= sizeof(info) && info.Connected) {
                            node->connected_since = info.ConnectedSince;
                        }
                        else {
                            node->connected_since = 0;
                        }
                        node->live_unclaimed = true;
                    }

                    // Give the other Wiimote's worker a moment to notice it is live too, so the earlier connection wins
                    if (GetTickCount64() - live_first_tick < 30) continue;

                    if (!ClaimPlayerSlot(node)) continue;
                    node->live_unclaimed = false;
                }

                int p_idx = node->player_index.load();
                if (p_idx != current_p_idx && p_idx >= 0) {
                    led_flag = 0x10 << (p_idx < 2 ? p_idx : 0);
                    uint8_t led_buf[2] = { 0x11, static_cast<uint8_t>(led_flag | (is_rumbling ? 0x01 : 0x00)) };
                    std::lock_guard<std::mutex> devLock(node->devWriteMutex);
                    if (WriteFile(node->WriteHandle(), led_buf, sizeof(led_buf), &bytesWritten, NULL) && bytesWritten == sizeof(led_buf)) {
                        current_p_idx = p_idx;
                    }
                }

                // Rumble must be serviced on every poll, independent of whether we emit a sample
                {
                    bool current_wants_rumble = node->game_wants_rumble.load();

                    if (current_wants_rumble != is_rumbling) {
                        is_rumbling = current_wants_rumble;
                        int rp_idx = node->player_index.load();
                        uint8_t rumble_buf[2] = { 0x11, static_cast<uint8_t>((0x10 << (rp_idx < 2 ? rp_idx : 0)) | (is_rumbling ? 0x01 : 0x00)) };
                        std::lock_guard<std::mutex> devLock(node->devWriteMutex);
                        WriteFile(node->WriteHandle(), rumble_buf, sizeof(rumble_buf), &bytesWritten, NULL);
                    }
                }

                // ---- Only process/emit when there is something new (or the heartbeat is due) ----
                // This keeps the IR/accel filters running once per real report, regardless of the
                // poll rate, and avoids flooding the host with duplicate samples.
                {
                    ULONGLONG nowTick = GetTickCount64();
                    if (!report_changed && !force_emit && (nowTick - last_emit_tick) < kHeartbeatMs) {
                        continue;
                    }
                    last_emit_tick = nowTick;
                    force_emit = false;
                    sent_neutral = false;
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
                    uint8_t new_sx = reportState.ext.nunchuk.sx;
                    uint8_t new_sy = reportState.ext.nunchuk.sy;
                    uint8_t ext5 = reportState.ext.raw[5];
                    uint8_t new_btn = ext5 & 0x0C; // C / Z bits (active low)

                    // Any change in accel, stick or buttons proves the nunchuk is alive. Watching only the
                    // accelerometer made a nunchuk resting on a table "disappear" (stick forced to center,
                    // C/Z dropped) whenever the accel noise happened to be static for 350 ms.
                    if (new_ax != last_nun_ax || new_ay != last_nun_ay || new_az != last_nun_az ||
                        new_sx != last_nun_sx || new_sy != last_nun_sy || new_btn != last_nun_btn) {
                        last_nun_ax = new_ax; last_nun_ay = new_ay; last_nun_az = new_az;
                        last_nun_sx = new_sx; last_nun_sy = new_sy; last_nun_btn = new_btn;
                        last_nun_change_time = GetTickCount64();
                    }

                    nun_x = new_sx;
                    nun_y = new_sy;
                    nun_ax = new_ax; nun_ay = new_ay; nun_az = new_az;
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

                if (mouseMode) {
                    // Throttled: the old code re-enumerated every HID device on every loop iteration
                    // while FakerInput was missing, which is extremely expensive.
                    if (node->fakerHandle == INVALID_HANDLE_VALUE) {
                        ULONGLONG nowTick = GetTickCount64();
                        if ((nowTick - node->last_attach_attempt_time) >= kFakerRetryMs) {
                            node->last_attach_attempt_time = nowTick;
                            node->fakerHandle = AcquireFakerInputHandle(node->player_index.load());
                        }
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

                if (mouseMode) {
                    double norm_x_val = 0.5;
                    double norm_y = 0.5;
                    const bool sensorTop = g_sensor_bar_is_top.load();

                    if (ir_x < 1020 && ir_y < 1020) {
                        double raw_x = 1023.0 - static_cast<double>(ir_x);
                        double centered_x = (raw_x - 512.0) * 1.5;
                        double scaled_raw_x = std::max(0.0, std::min(1023.0, 512.0 + centered_x));
                        norm_x_val = scaled_raw_x / 1023.0;

                        double centered_y = (static_cast<double>(ir_y) - 384.0) * 1.5;
                        double scaled_raw_y = std::max(0.0, std::min(767.0, 384.0 + centered_y));
                        double y_min = sensorTop ? 40.0 : 0.0;
                        double y_max = sensorTop ? 767.0 : 727.0;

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

                    // Call the host FIRST so its button / wheel bindings take effect on this very report.
                    if (g_CSharpCallback != nullptr) {
                        WiimoteInteropState state = {};
                        state.playerIndex = node->player_index.load();
                        state.batteryLevel = reportState.battery;

                        // Same AccelX scaling as gamepad mode so the host can apply the identical tilt thresholds
                        state.accelX = static_cast<int16_t>(std::clamp(acc_offset_x * (32767.0f / 104.0f), -32768.0f, 32767.0f));
                        // Mouse mode only: AccelY carries the extended-Y tilt value (+-248 -> +-32767, positive = down)
                        state.accelY = static_cast<int16_t>(std::clamp(extended_y * (32767.0f / 248.0f), -32768.0f, 32767.0f));

                        // All buttons, using the same bit layout as gamepad mode (host decodes them)
                        std::uint16_t wb = DS4Btn::DPad_None;
                        bool mu = reportState.buttons.Up();
                        bool md = reportState.buttons.Down();
                        bool ml = reportState.buttons.Left();
                        bool mr = reportState.buttons.Right();
                        wb &= ~0x0F;
                        if (mu && mr)        wb |= DS4Btn::DPad_NorthEast;
                        else if (mu && ml)   wb |= DS4Btn::DPad_NorthWest;
                        else if (md && mr)   wb |= DS4Btn::DPad_SouthEast;
                        else if (md && ml)   wb |= DS4Btn::DPad_SouthWest;
                        else if (mu)         wb |= DS4Btn::DPad_North;
                        else if (md)         wb |= DS4Btn::DPad_South;
                        else if (ml)         wb |= DS4Btn::DPad_West;
                        else if (mr)         wb |= DS4Btn::DPad_East;
                        else                 wb |= DS4Btn::DPad_None;
                        if (reportState.buttons.One())   wb |= DS4Btn::Square;
                        if (reportState.buttons.Two())   wb |= DS4Btn::Triangle;
                        if (reportState.buttons.A())     wb |= DS4Btn::Cross;
                        if (reportState.buttons.B())     wb |= DS4Btn::Circle;
                        if (reportState.buttons.Minus()) wb |= DS4Btn::Share;
                        if (reportState.buttons.Plus())  wb |= DS4Btn::Options;
                        state.wButtons = wb;
                        state.bSpecial = reportState.buttons.Home() ? DS4Btn::Special_PS : 0;

                        g_CSharpCallback(state);
                    }

                    if (node->fakerHandle != INVALID_HANDLE_VALUE) {
                        // Mouse buttons and vertical wheel come from the host's per-Wiimote bindings (calibration.ini).
                        // Defaults (A=left, B=right, Home=middle, Minus=button 4, Plus=button 5, D-pad Up/Down=wheel)
                        // are applied by the host, so behaviour is unchanged unless the user remaps them.
                        BYTE mouse_buttons = node->ext_mouse_buttons.load();
                        BYTE wheel = static_cast<BYTE>(node->ext_wheel.load());

                        if (node->has_valid_dots || mouse_buttons != node->last_mouse_buttons || wheel != 0) {
                            SendFakerInputAbsoluteMouse(node->fakerHandle, abs_x, abs_y, mouse_buttons, wheel);
                            node->last_mouse_buttons = mouse_buttons;
                        }
                    }
                }
                else {
                    std::uint16_t wButtons = DS4Btn::DPad_None;
                    std::uint8_t bSpecial = 0;

                    if (reportState.buttons.A())     wButtons |= DS4Btn::Cross;
                    if (reportState.buttons.B())     wButtons |= DS4Btn::Circle;
                    if (reportState.buttons.One())   wButtons |= DS4Btn::Square;
                    if (reportState.buttons.Two())   wButtons |= DS4Btn::Triangle;

                    if (reportState.buttons.Minus()) wButtons |= DS4Btn::Share;
                    if (reportState.buttons.Plus())  wButtons |= DS4Btn::Options;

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

                    std::uint8_t rx = 128, ry = 128;
                    if (node->has_nunchuk) {
                        rx = nun_x; ry = 255 - nun_y;
                        if (nun_c) wButtons |= DS4Btn::L1;
                        if (nun_z) wButtons |= DS4Btn::R1;
                    }

                    if (node->has_valid_dots && ir_x < 1020 && ir_y < 1020) {
                        int centered_x = 512 - static_cast<int>(ir_x);
                        int scaled_x = static_cast<int>(std::round((centered_x * 1.5 * 32767.0) / 512.0));
                        std::int16_t raw_lx = static_cast<SHORT>(std::max(-32768, std::min(scaled_x, 32767)));

                        int center_y_ref = g_sensor_bar_is_top.load() ? (384 - 60) : (384 + 60);
                        int centered_y = center_y_ref - static_cast<int>(ir_y);
                        int scaled_y = static_cast<int>(std::round((centered_y * 1.5 * 32767.0) / 384.0));
                        std::int16_t raw_ly = static_cast<SHORT>(std::max(-32768, std::min(scaled_y, 32767)));

                        if (node->invert_x) raw_lx = -raw_lx;
                        if (node->invert_y) raw_ly = -raw_ly;

                        int ds4_lx_int = (raw_lx + 32768) / 256;
                        int ds4_ly_int = (32767 - raw_ly) / 256;

                        node->last_lx = static_cast<std::uint8_t>(std::clamp(ds4_lx_int, 0, 255));
                        node->last_ly = static_cast<std::uint8_t>(std::clamp(ds4_ly_int, 0, 255));
                    }

                    std::uint8_t lx = node->last_lx;
                    std::uint8_t ly = node->last_ly;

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
                        state.batteryLevel = reportState.battery;

                        g_CSharpCallback(state);
                    }
                }
            }
        }
        else {
            // Device gone: end the node immediately (as before), after releasing everything on the host side.
            const DWORD err = GetLastError();
            node->exit_error = err;
            node->exit_reason = 1;
            LogMsg("Player %d: GET_STATE failed, error %lu - ending node", node->player_index.load(),
                static_cast<unsigned long>(err));
            device_gone = true;
            break;
        }
    }

    // However the worker ends, leave the host with a neutral state (inputs released, sticks centred, nunchuk zeroed)
    if (!sent_neutral) {
        EmitNeutralState(node);
        sent_neutral = true;
    }

    // Don't write to a device that is gone: Bluetooth writes to a vanished device can block for seconds.
    if (!device_gone && node->WriteHandle() != INVALID_HANDLE_VALUE) {
        int p_idx = node->player_index.load();
        uint8_t rumble_off[2] = { 0x11, static_cast<uint8_t>(0x10 << (p_idx < 2 ? p_idx : 0)) };
        std::lock_guard<std::mutex> devLock(node->devWriteMutex);
        WriteFile(node->WriteHandle(), rumble_off, sizeof(rumble_off), &bytesWritten, NULL);
    }

    // Don't leave a mouse button stuck down if we exit while in mouse mode
    if (node->fakerHandle != INVALID_HANDLE_VALUE && node->last_mouse_buttons != 0) {
        SendFakerInputAbsoluteMouse(node->fakerHandle, node->last_abs_x, node->last_abs_y, 0, 0);
        node->last_mouse_buttons = 0;
    }

    node->StopAudioThread();
    node->RemoveOutputDevices();
    node->is_active = false;
    node->is_streaming = false;
}

struct EnumCandidate {
    std::wstring path;
    std::string hwId;
    std::string instanceId;
};

void DeviceEnumerationLoop() {
    char exePath[MAX_PATH];
    GetModuleFileNameA(NULL, exePath, MAX_PATH);
    std::string exeStr(exePath);
    std::string exeDir = exeStr.substr(0, exeStr.find_last_of("\\/"));
    std::string iniPath = exeDir + "\\calibration.ini";

    EnsureCalibrationFileExists(iniPath);
    g_iniPath = iniPath;

    // Fresh log per run
    {
        std::lock_guard<std::mutex> lk(g_logMutex);
        g_logPath = exeDir + "\\wiimote_bridge.log";
        FILE* f = nullptr;
        if (fopen_s(&f, g_logPath.c_str(), "w") == 0 && f) fclose(f);
    }

    const bool useSeparateWriteHandle = GetPrivateProfileIntA("Global", "separate_write_handle", 1, iniPath.c_str()) != 0;
    LogMsg("Monitor started. separate_write_handle=%d, poll=%d us", useSeparateWriteHandle ? 1 : 0, kPollIntervalUs);

    while (g_running) {
        // Step 1: Collect dead nodes under lock and clear their player slot, but DO NOT block-join under the lock
        std::vector<std::unique_ptr<WiimoteNode>> dead_nodes;
        size_t activeCount = 0;
        {
            std::lock_guard<std::mutex> lock(g_nodesMutex);
            for (auto it = g_active_nodes.begin(); it != g_active_nodes.end(); ) {
                if (!(*it)->is_active) {
                    int p = (*it)->player_index.load();
                    if (p >= 0 && p < 2 && g_player_nodes[p].load() == it->get()) {
                        g_player_nodes[p].store(nullptr, std::memory_order_release);
                    }
                    LogMsg("Node ended: player %d (0 = never assigned), reason=%d, error=%lu, device=%s", p + 1,
                        (*it)->exit_reason.load(), static_cast<unsigned long>((*it)->exit_error.load()),
                        NarrowTail((*it)->devicePath).c_str());

                    dead_nodes.push_back(std::move(*it));
                    it = g_active_nodes.erase(it);
                }
                else { ++it; }
            }
            activeCount = g_active_nodes.size();
        }

        // Step 2: Clean up dead nodes outside of g_nodesMutex so audio path is NEVER blocked
        for (auto& dead : dead_nodes) {
            dead->CancelPendingIo();
            dead->StopAudioThread();
            if (dead->worker.joinable()) dead->worker.join();
            dead->RemoveOutputDevices();
            dead->CloseDeviceHandles();
        }
        dead_nodes.clear();

        // Step 3: discover Wiimotes (skipped while both player slots are occupied)
        if (activeCount < 2) {
            std::vector<EnumCandidate> candidates;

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
                        EnumCandidate cand;
                        cand.path = detailData->DevicePath;

                        char hwIdBuf[512] = { 0 };
                        SetupDiGetDeviceRegistryPropertyA(deviceInfoTable, &devInfoData, SPDRP_HARDWAREID, NULL, (PBYTE)hwIdBuf, sizeof(hwIdBuf), NULL);
                        cand.hwId = ToUpper(hwIdBuf);

                        char instanceIdBuf[512] = { 0 };
                        SetupDiGetDeviceInstanceIdA(deviceInfoTable, &devInfoData, instanceIdBuf, sizeof(instanceIdBuf), NULL);
                        cand.instanceId = instanceIdBuf;

                        candidates.push_back(std::move(cand));
                    }
                    LocalFree(detailData); index++;
                }
                SetupDiDestroyDeviceInfoList(deviceInfoTable);
            }

            if (!candidates.empty()) {
                std::lock_guard<std::mutex> lock(g_nodesMutex);

                for (const auto& cand : candidates) {
                    if (g_active_nodes.size() >= 2) break;

                    // Skip devices we are already running
                    bool already_connected = false;
                    for (const auto& node : g_active_nodes) {
                        if (node->devicePath == cand.path && node->is_active) { already_connected = true; break; }
                    }
                    if (already_connected) continue;

                    HANDLE hDev = CreateFileW(cand.path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
                    if (hDev == INVALID_HANDLE_VALUE) continue;

                    auto newNode = std::make_unique<WiimoteNode>();
                    newNode->devicePath = cand.path;
                    newNode->hardware_id = cand.hwId;
                    newNode->instance_id = cand.instanceId;
                    newNode->devHandle = hDev;

                    // Optional second handle for output reports (off by default; see calibration.ini)
                    if (useSeparateWriteHandle) {
                        HANDLE hWrite = CreateFileW(cand.path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
                        if (hWrite != INVALID_HANDLE_VALUE) newNode->writeHandle = hWrite;
                    }

                    // No slot yet: the worker claims one when this Wiimote first sends live data.
                    newNode->is_active = true;

                    LogMsg("Node created (slot pending), device=%s", NarrowTail(cand.path).c_str());

                    newNode->worker = std::thread(WiimoteWorker, newNode.get());
                    g_active_nodes.push_back(std::move(newNode));
                }
            }
        }
        Sleep(1000);
    }
}

extern "C" {

    // Safe to call at any time (including while the monitor is running): every field is atomic and the
    // workers re-read them on each iteration. The host calls this when the user switches modes.
    __declspec(dllexport) void __stdcall ConfigureWiimoteBridge(bool mouse, bool sensorTop, int invX, int invY, int inv1X, int inv1Y, int inv2X, int inv2Y) {
        g_sensor_bar_is_top = sensorTop;
        g_invX_arg = invX;
        g_invY_arg = invY;
        g_inv1X_arg = inv1X;
        g_inv1Y_arg = inv1Y;
        g_inv2X_arg = inv2X;
        g_inv2Y_arg = inv2Y;
        g_mouse_cmd = mouse; // written last so the other settings are in place when the mode flips
    }

    __declspec(dllexport) void __stdcall StartWiimoteMonitor(WiimoteStateCallback callback) {
        if (g_running) return;

        // Process-wide: 1 ms system timer resolution, and opt out of Windows' timer-resolution throttling
        if (!g_timerPeriodRaised) {
            timeBeginPeriod(1);
            g_timerPeriodRaised = true;
        }
        DisableProcessTimerThrottling();

        {
            std::lock_guard<std::mutex> lock(g_nodesMutex);
            g_slotRecords.clear();   // new run: no remembered Wiimotes or player slots
        }

        g_CSharpCallback = callback;
        g_running = true;
        g_mainLoopThread = std::thread(DeviceEnumerationLoop);
    }

    __declspec(dllexport) void __stdcall StopWiimoteMonitor() {
        g_running = false;
        if (g_mainLoopThread.joinable()) g_mainLoopThread.join();

        g_player_nodes[0].store(nullptr, std::memory_order_release);
        g_player_nodes[1].store(nullptr, std::memory_order_release);

        // Take ownership of the nodes, then shut them down OUTSIDE the lock.
        std::vector<std::unique_ptr<WiimoteNode>> nodes;
        {
            std::lock_guard<std::mutex> lock(g_nodesMutex);
            nodes = std::move(g_active_nodes);
            g_active_nodes.clear();
        }

        for (auto& node : nodes) {
            node->is_active = false;
            node->StopAudioThread();
            node->CancelPendingIo();
        }

        // Join (instead of detach) so no worker can touch a node after it is destroyed. Handles are
        // closed only after the worker has exited because it still sends its final rumble-off report.
        for (auto& node : nodes) {
            if (node->worker.joinable()) node->worker.join();
            node->RemoveOutputDevices();
            node->CloseDeviceHandles();
        }
        nodes.clear();

        if (g_timerPeriodRaised) {
            timeEndPeriod(1);
            g_timerPeriodRaised = false;
        }
    }

    __declspec(dllexport) void __stdcall SetWiimoteRumble(int playerIndex, bool enableRumble) {
        if (playerIndex < 0 || playerIndex >= 2) return;
        WiimoteNode* node = g_player_nodes[playerIndex].load(std::memory_order_acquire);
        if (node && node->is_active) {
            if (node->game_wants_rumble != enableRumble) {
                node->game_wants_rumble = enableRumble;
            }
        }
    }

    // Mouse mode: host supplies the FakerInput button mask (bit0 left, bit1 right, bit2 middle, bit3 X1, bit4 X2)
    // and vertical wheel (+1 up, -1 down) that this Wiimote sends with every pointer report.
    __declspec(dllexport) void __stdcall SetWiimoteMouseOverride(int playerIndex, uint8_t buttons, int8_t wheel) {
        if (playerIndex < 0 || playerIndex >= 2) return;
        WiimoteNode* node = g_player_nodes[playerIndex].load(std::memory_order_acquire);
        if (node) {
            node->ext_mouse_buttons = buttons;
            node->ext_wheel = wheel;
        }
    }

    __declspec(dllexport) void __stdcall GetWiimoteConfig(int playerIndex, bool* invX, bool* invY, float* yaw, float* pitch, float* roll, float* sens, float* dz, char* hwIdOut, int hwIdMaxLength) {
        if (playerIndex >= 0 && playerIndex < 2) {
            WiimoteNode* node = g_player_nodes[playerIndex].load(std::memory_order_acquire);
            if (node && node->is_active) {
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

    // ========================================================================
    // Exported Wiimote Speaker Control Functions (Lock-free node dispatch)
    // ========================================================================

    __declspec(dllexport) void __stdcall InitWiimoteSpeaker(int playerIndex);
    __declspec(dllexport) void __stdcall SetWiimoteSpeakerVolume(int playerIndex, uint8_t volume);
    __declspec(dllexport) void __stdcall SetWiimoteSpeakerMute(int playerIndex, bool mute);
    __declspec(dllexport) void __stdcall PlayWiimoteDebugBeep(int playerIndex, int frequencyHz, int durationMs);
    __declspec(dllexport) void __stdcall SendWiimoteSpeakerData(int playerIndex, const uint8_t* adpcmData, int length);

    __declspec(dllexport) void __stdcall InitWiimoteSpeaker(int playerIndex) {
        if (playerIndex < 0 || playerIndex >= 2) return;
        WiimoteNode* node = g_player_nodes[playerIndex].load(std::memory_order_acquire);
        if (node && node->is_active) {
            InitializeWiimoteSpeakerHardware(node);
        }
    }

    __declspec(dllexport) void __stdcall SetWiimoteSpeakerMute(int playerIndex, bool mute) {
        if (playerIndex < 0 || playerIndex >= 2) return;
        WiimoteNode* node = g_player_nodes[playerIndex].load(std::memory_order_acquire);
        if (node && node->is_active) {
            node->speaker_muted = mute;
            if (node->devHandle != INVALID_HANDLE_VALUE) {
                DWORD written = 0;
                bool rumble = node->game_wants_rumble.load();
                uint8_t rpt19[2] = { 0x19, static_cast<uint8_t>((mute ? 0x04 : 0x00) | (rumble ? 0x01 : 0x00)) };
                std::lock_guard<std::mutex> devLock(node->devWriteMutex);
                WriteFile(node->WriteHandle(), rpt19, sizeof(rpt19), &written, NULL);
            }
        }
    }

    __declspec(dllexport) void __stdcall SetWiimoteSpeakerVolume(int playerIndex, uint8_t volume) {
        if (playerIndex < 0 || playerIndex >= 2) return;
        WiimoteNode* node = g_player_nodes[playerIndex].load(std::memory_order_acquire);
        if (node && node->is_active) {
            node->speaker_volume = volume;
            if (node->speaker_ready.load() && node->devHandle != INVALID_HANDLE_VALUE) {
                WriteWiimoteRegister(node, 0xA20005, &volume, 1);
            }
        }
    }

    __declspec(dllexport) void __stdcall PlayWiimoteDebugBeep(int playerIndex, int frequencyHz, int durationMs) {
        if (playerIndex < 0 || playerIndex >= 2) return;
        WiimoteNode* node = g_player_nodes[playerIndex].load(std::memory_order_acquire);
        if (node && node->is_active) {
            ExecuteDebugBeep(node, durationMs > 0 ? durationMs : 500);
        }
    }

    __declspec(dllexport) void __stdcall SendWiimoteSpeakerData(int playerIndex, const uint8_t* adpcmData, int length) {
        if (playerIndex < 0 || playerIndex >= 2 || !adpcmData || length <= 0) return;

        WiimoteNode* node = g_player_nodes[playerIndex].load(std::memory_order_acquire);
        if (node && node->is_active && node->audioRunning && node->speaker_ready.load(std::memory_order_relaxed)) {
            std::lock_guard<std::mutex> audioLock(node->audioMutex);

            // Smooth jitter queue (keep up to 24 packets = ~320ms buffer, drop oldest 1 if overflowing)
            while (node->audioQueue.size() >= 24) {
                node->audioQueue.pop();
            }

            std::vector<uint8_t> chunk(adpcmData, adpcmData + std::min(length, 20));
            node->audioQueue.push(std::move(chunk));
            node->audioCv.notify_one();
        }
    }
}