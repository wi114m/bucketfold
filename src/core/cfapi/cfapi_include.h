#pragma once

// Include the Cloud Files API through this header, as the first include of a .cpp file.
//
// cfapi.h uses NTSTATUS but does not declare it (it lives in winternl.h), and the STATUS_*
// values we answer callbacks with come from ntstatus.h, which clashes with the subset that
// windows.h defines unless WIN32_NO_STATUS is set while windows.h is included.

#ifndef WIN32_NO_STATUS
#define WIN32_NO_STATUS
#define BF_UNDEF_WIN32_NO_STATUS
#endif
#include <windows.h>
#ifdef BF_UNDEF_WIN32_NO_STATUS
#undef WIN32_NO_STATUS
#undef BF_UNDEF_WIN32_NO_STATUS
#endif
#include <ntstatus.h>
#include <winternl.h>

#include <cfapi.h>

#pragma comment(lib, "cldapi.lib")
