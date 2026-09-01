#ifndef VJOYINTERFACE_H
#define VJOYINTERFACE_H

#include <windows.h>
#include "public.h"

#ifdef VJOYINTERFACE_EXPORTS
#define VJOYINTERFACE_API __declspec(dllexport)
#else
#define VJOYINTERFACE_API __declspec(dllimport)
#endif

#ifdef __cplusplus
extern "C" {
#endif

// General Driver Information
VJOYINTERFACE_API BOOL __cplusplus_wrapper_vJoyEnabled(void);
VJOYINTERFACE_API BOOL vJoyEnabled(void);
VJOYINTERFACE_API SHORT GetvJoyVersion(void);
VJOYINTERFACE_API PVOID GetvJoyProductString(void);
VJOYINTERFACE_API PVOID GetvJoyManufacturerString(void);
VJOYINTERFACE_API PVOID GetvJoySerialNumberString(void);
VJOYINTERFACE_API BOOL DriverMatch(WORD* DllVer, WORD* DrvVer);
VJOYINTERFACE_API BOOL RegisterRemovalCB(void (WINAPI *CB)(BOOL, BOOL, PVOID), PVOID data);

// Device Status & Capabilities
VJOYINTERFACE_API VjdStat GetVJDStatus(UINT rID);
VJOYINTERFACE_API INT GetVJDButtonNumber(UINT rID);
VJOYINTERFACE_API INT GetVJDDiscPovNumber(UINT rID);
VJOYINTERFACE_API INT GetVJDContPovNumber(UINT rID);
VJOYINTERFACE_API BOOL GetVJDAxisExist(UINT rID, UINT Axis);
VJOYINTERFACE_API BOOL GetVJDAxisMax(UINT rID, UINT Axis, LONG* Max);
VJOYINTERFACE_API BOOL GetVJDAxisMin(UINT rID, UINT Axis, LONG* Min);

// Device Acquisition & Control
VJOYINTERFACE_API BOOL AcquireVJD(UINT rID);
VJOYINTERFACE_API VOID RelinquishVJD(UINT rID);
VJOYINTERFACE_API BOOL UpdateVJD(UINT rID, PVOID pData);
VJOYINTERFACE_API BOOL ResetVJD(UINT rID);
VJOYINTERFACE_API BOOL ResetAll(void);
VJOYINTERFACE_API BOOL ResetButtons(UINT rID);
VJOYINTERFACE_API BOOL ResetPovs(UINT rID);

// Write Position Elements
VJOYINTERFACE_API BOOL SetAxis(LONG Value, UINT rID, UINT Axis);
VJOYINTERFACE_API BOOL SetBtn(BOOL Status, UINT rID, UCHAR nBtn);
VJOYINTERFACE_API BOOL SetDiscPov(DWORD Value, UINT rID, UCHAR nPov);
VJOYINTERFACE_API BOOL SetContPov(DWORD Value, UINT rID, UCHAR nPov);

#ifdef __cplusplus
}
#endif

#endif // VJOYINTERFACE_H
