#ifndef PUBLIC_H
#define PUBLIC_H

#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

// vJoy Device Interface GUID
// {F15FE89C-9C31-4596-9051-A26330412850}
DEFINE_GUID(GUID_DEVINTERFACE_VJOY, 
    0xF15FE89C, 0x9C31, 0x4596, 0x90, 0x51, 0xA2, 0x63, 0x30, 0x41, 0x28, 0x50);

#define VENDOR_N_ID     0x1234
#define PRODUCT_N_ID    0xBEAD

// Device Status Enum
typedef enum VjdStat {
    VJD_STAT_OWN,   // The vJoy Device is owned by this application
    VJD_STAT_FREE,  // The vJoy Device is NOT owned by any application and can be acquired
    VJD_STAT_BUSY,  // The vJoy Device is owned by another application
    VJD_STAT_MISS,  // The vJoy Device is missing or disabled
    VJD_STAT_UNKN   // Unknown status
} VjdStat;

// HID Usages for Joystick Axes
#define HID_USAGE_X           0x30
#define HID_USAGE_Y           0x31
#define HID_USAGE_Z           0x32
#define HID_USAGE_RX          0x33
#define HID_USAGE_RY          0x34
#define HID_USAGE_RZ          0x35
#define HID_USAGE_SL0         0x36
#define HID_USAGE_SL1         0x37
#define HID_USAGE_WHL         0x38
#define HID_USAGE_POV         0x39
#define HID_USAGE_ACCELERATOR 0xC4
#define HID_USAGE_BRAKE       0xC5
#define HID_USAGE_CLUTCH      0xC6
#define HID_USAGE_STEERING    0xC7
#define HID_USAGE_AILERON     0xB0
#define HID_USAGE_RUDDER      0xBA
#define HID_USAGE_THROTTLE    0xBB

#define VJOY_NUMBER_OF_BUTTONS 128

// Position Data Structure
#pragma pack(push, 1)
typedef struct _JOYSTICK_POSITION {
    BYTE    bDevice;        // Device ID (1-16)
    LONG    wAxisX;         // Axis X position
    LONG    wAxisY;         // Axis Y position
    LONG    wAxisZ;         // Axis Z position
    LONG    wAxisXRot;      // Axis Rx position
    LONG    wAxisYRot;      // Axis Ry position
    LONG    wAxisZRot;      // Axis Rz position
    LONG    wSlider;        // Slider position
    LONG    wDial;          // Dial / Slider 1 position
    LONG    wWheel;         // Wheel position
    LONG    wAxisVBRX;      // Reserved
    LONG    wAxisVBRY;      // Reserved
    LONG    wAxisVBZZ;      // Reserved
    LONG    lButtons;       // Buttons 1 - 32 (Bitmask)
    DWORD   bHats;          // Discrete/Continuous POV 1
    DWORD   bHatsEx1;       // Continuous POV 2
    DWORD   bHatsEx2;       // Continuous POV 3
    DWORD   bHatsEx3;       // Continuous POV 4
    LONG    lButtonsEx1;    // Buttons 33 - 64
    LONG    lButtonsEx2;    // Buttons 65 - 96
    LONG    lButtonsEx3;    // Buttons 97 - 128
} JOYSTICK_POSITION, *PJOYSTICK_POSITION;

typedef struct _JOYSTICK_POSITION_V2 {
    BYTE    bDevice;
    LONG    wAxisX;
    LONG    wAxisY;
    LONG    wAxisZ;
    LONG    wAxisXRot;
    LONG    wAxisYRot;
    LONG    wAxisZRot;
    LONG    wSlider;
    LONG    wDial;
    LONG    wWheel;
    LONG    wAxisVBRX;
    LONG    wAxisVBRY;
    LONG    wAxisVZ;
    LONG    wVRX;
    LONG    wVRY;
    LONG    wVRZ;
    LONG    lButtons;
    DWORD   bHats;
    DWORD   bHatsEx1;
    DWORD   bHatsEx2;
    DWORD   bHatsEx3;
    LONG    lButtonsEx1;
    LONG    lButtonsEx2;
    LONG    lButtonsEx3;
    LONG    wAccelerator;
    LONG    wBrake;
    LONG    wClutch;
    LONG    wSteering;
    LONG    wAileron;
    LONG    wRudder;
    LONG    wThrottle;
} JOYSTICK_POSITION_V2, *PJOYSTICK_POSITION_V2;
#pragma pack(pop)

#ifdef __cplusplus
}
#endif

#endif // PUBLIC_H
