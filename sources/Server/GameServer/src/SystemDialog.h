#pragma once

#if defined(NDEBUG) && defined(WIN32_DLG)
#undef WIN32_DLG
#endif

extern void CreateMainDialog(HINSTANCE hInst, HWND hParent);
extern void SystemReport(DWORD dwTime);
extern void MapReport();
extern HWND g_SysDlg;

#define WM_USER_MAP (WM_USER + 0x100)
#define WM_USER_LOG (WM_USER + 0x101)
