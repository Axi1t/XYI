
#include "Stdafx.h"
#include "GameApp.h"
#include "../proj/resource.h"
#include "SystemDialog.h"
#include "lua_gamectrl.h"
#include "CharScript.h"
#include "GameDB.h"
#include "Config.h"
#include <atomic>
#include <vector>

#ifdef WIN32_DLG

HWND g_SysDlg   = NULL;
HWND g_ReportView = NULL;
HWND g_MapView  = NULL;
long  g_lViewAtMapX  = 0;
long  g_lViewAtMapY  = 0;
long  g_lMouseAtMapX = 0;
long  g_lMouseAtMapY = 0;
BOOL  g_bShowView    = 0;

namespace {
std::atomic<int> g_unitScale{1};

int GetUnitScale()
{
	int scale = g_unitScale.load(std::memory_order_relaxed);
	if (scale < 1) return 1;
	if (scale > 8) return 8;
	return scale;
}

}

BOOL IsMouseLocation(int x, int y)
{
	int xoff = abs(x - g_lMouseAtMapX);
	int yoff = abs(y - g_lMouseAtMapY);

	if(xoff < 4 && yoff < 4)
	{
		return TRUE;
	}

	return FALSE;
}

BOOL CALLBACK DlgProc(HWND hwndDlg, UINT uMsg, WPARAM wParam, LPARAM lParam)
{
    switch(uMsg)
    {
		case WM_INITDIALOG:
        {
			HWND hCheck = GetDlgItem(hwndDlg, IDC_CHECK_CHA_LOG);
			if (hCheck) SendMessage(hCheck, BM_SETCHECK, BST_UNCHECKED, 0);
			if (g_pGameApp)
				g_pGameApp->SetEntityEnableLog(false);


			// Add by lark.li 20080330 begin
			::SetWindowText(hwndDlg, RES_STRING(GM_SYSTEMDIALOG_CPP_00002));
			::SetDlgItemText(hwndDlg, IDC_CHECK_CHA_LOG, RES_STRING(GM_SYSTEMDIALOG_CPP_00003));
			::SetDlgItemText(hwndDlg, IDC_CHECK_VIEW, RES_STRING(GM_SYSTEMDIALOG_CPP_00004));
			// End

			break;
        }
        case WM_KEYDOWN:
        {
            break;
        }
        case WM_COMMAND:
		{
			if(wParam==IDC_BUT_ZOOM1)
			{
				int scale = GetUnitScale() * 2;
				if(scale >= 8) scale = 8;
				g_unitScale.store(scale, std::memory_order_relaxed);
			}
			else if(wParam==IDC_BUT_ZOOM2)
			{
				int scale = GetUnitScale();
				if(scale > 1) scale /= 2;
				g_unitScale.store(scale, std::memory_order_relaxed);
			}
			else if(wParam==IDC_VIEWLOG)
			{
				char szLogViewer[MAX_PATH];
				if (GetModuleFileNameA(NULL, szLogViewer, MAX_PATH) > 0)
				{
					char* pLastSlash = strrchr(szLogViewer, '\\');
					if (pLastSlash) *(pLastSlash + 1) = '\0';
					else szLogViewer[0] = '\0';
					strncat_s(szLogViewer, MAX_PATH, "logvwr.exe", _TRUNCATE);
					if (GetFileAttributesA(szLogViewer) != INVALID_FILE_ATTRIBUTES)
						WinExec(szLogViewer, SW_SHOW);
				}
				break;
			}
			else if(wParam==IDC_CHECK_VIEW)
			{
				HWND hCheck = GetDlgItem(hwndDlg, IDC_CHECK_VIEW);
				if (hCheck && BST_CHECKED==SendMessage(hCheck, BM_GETCHECK, 0, 0))
				{
					g_bShowView = TRUE;	
				}
				else
				{
					g_bShowView = FALSE;	
				}
			}
			else if (wParam==IDC_CHECK_CHA_LOG)
			{
				HWND hCheck = GetDlgItem(hwndDlg, IDC_CHECK_CHA_LOG);
				if (g_pGameApp)
				{
					if (hCheck && BST_CHECKED==SendMessage(hCheck, BM_GETCHECK, 0, 0))
						g_pGameApp->SetEntityEnableLog(true);
					else
						g_pGameApp->SetEntityEnableLog(false);
				}
			}
			break;
		}
		case WM_USER_LOG: // SendMessagelog
		{
			// g_pGameApp->AddLog((const char*)lParam);
			break;	
		}
		case WM_CLOSE:
		{
			DestroyWindow(hwndDlg);
			break;
		}
	}
	return FALSE;
}

BOOL CALLBACK ReportDlgProc(HWND hwndDlg, UINT uMsg, WPARAM wParam, LPARAM lParam)
{
    switch(uMsg)
    {
        case WM_INITDIALOG:
        {
			char szRes[255];
			HWND hPID = GetDlgItem(hwndDlg, IDC_PID);
			if (_snprintf_s(szRes, sizeof(szRes), _TRUNCATE, "%d", GetCurrentProcessId()) < 0) szRes[0] = '\0';
			if (hPID) SetWindowText(hPID, szRes);

			HWND hConfigDir = GetDlgItem(hwndDlg, IDC_RES_DIR);
			if (_snprintf_s(szRes, sizeof(szRes), _TRUNCATE, "[%s]", szConfigFileN) < 0) szRes[0] = '\0';
			if (hConfigDir) SetWindowText(hConfigDir, szRes);

			HWND hResDir = GetDlgItem(hwndDlg, IDC_RES_DIR3);
			if (_snprintf_s(szRes, sizeof(szRes), _TRUNCATE, "[%s]", g_Config.m_szResDir) < 0) szRes[0] = '\0';
			if (hResDir) SetWindowText(hResDir, szRes);

			HWND hLogDir = GetDlgItem(hwndDlg, IDC_RES_DIR2);
			if (_snprintf_s(szRes, sizeof(szRes), _TRUNCATE, "[%s]", g_Config.m_szLogDir) < 0) szRes[0] = '\0';
			if (hLogDir) SetWindowText(hLogDir, szRes);

			// Add by lark.li 20080330 Begin
			::SetDlgItemText(hwndDlg, IDC_STATIC_GROUP1, RES_STRING(GM_SYSTEMDIALOG_CPP_00005));
			::SetDlgItemText(hwndDlg, IDC_STATIC_LBL1, RES_STRING(GM_SYSTEMDIALOG_CPP_00006));
			::SetDlgItemText(hwndDlg, IDC_STATIC_LBL2, RES_STRING(GM_SYSTEMDIALOG_CPP_00007));
			::SetDlgItemText(hwndDlg, IDC_STATIC_LBL3, RES_STRING(GM_SYSTEMDIALOG_CPP_00008));
			::SetDlgItemText(hwndDlg, IDC_STATIC_LBL4, RES_STRING(GM_SYSTEMDIALOG_CPP_00009));
			::SetDlgItemText(hwndDlg, IDC_STATIC_LBL5, RES_STRING(GM_SYSTEMDIALOG_CPP_00010));
			::SetDlgItemText(hwndDlg, IDC_STATIC_LBL6, RES_STRING(GM_SYSTEMDIALOG_CPP_00011));
			::SetDlgItemText(hwndDlg, IDC_STATIC_LBL7, RES_STRING(GM_SYSTEMDIALOG_CPP_00012));
			::SetDlgItemText(hwndDlg, IDC_STATIC_LBL8, RES_STRING(GM_SYSTEMDIALOG_CPP_00013));
			::SetDlgItemText(hwndDlg, IDC_STATIC_LBL9, RES_STRING(GM_SYSTEMDIALOG_CPP_00014));
			::SetDlgItemText(hwndDlg, IDC_STATIC_LBL10, RES_STRING(GM_SYSTEMDIALOG_CPP_00015));
			::SetDlgItemText(hwndDlg, IDC_STATIC_LBL11, RES_STRING(GM_SYSTEMDIALOG_CPP_00016));
			::SetDlgItemText(hwndDlg, IDC_STATIC_LBL12, RES_STRING(GM_SYSTEMDIALOG_CPP_00017));
			::SetDlgItemText(hwndDlg, IDC_STATIC_LBL13, RES_STRING(GM_SYSTEMDIALOG_CPP_00019));
			::SetDlgItemText(hwndDlg, IDC_STATIC_GROUP2, RES_STRING(GM_SYSTEMDIALOG_CPP_00018));
			::SetDlgItemText(hwndDlg, IDC_CLEAR, RES_STRING(GM_SYSTEMDIALOG_CPP_00021));
			::SetDlgItemText(hwndDlg, IDC_EXEC, RES_STRING(GM_SYSTEMDIALOG_CPP_00020));

			// End

			break;
        }
        case WM_KEYDOWN:
        {
            break;
        }
        case WM_COMMAND:
        {
            HWND hEdit1 = GetDlgItem(hwndDlg, IDC_EDIT1);
                    
            switch(wParam)
            {
                case IDC_EXEC:
                {
                    FILE *fp = fopen("tmp.txt", "wt");
                    if(fp==NULL) break;
                    char szText[8192];
                    int n = 0;
                    if (hEdit1)
                        n = GetWindowText(hEdit1, szText, 8192);
                    if (n > 0)
                    {
                        fwrite(szText, 1, static_cast<size_t>(n), fp);
                        fclose(fp);
                        if (g_pGameApp)
                            g_pGameApp->m_bExecLuaCmd = TRUE;
                    }
                    else
                    {
                        fclose(fp);
                    }
                    break;
                }
				case IDC_CLEAR:
				{
					if (hEdit1) SetWindowText(hEdit1, "");
					break;
				}
			}
			break;
        }

    }
    return FALSE;
}


void DrawMgrUnit(HDC dc, int map_sx, int map_sy, int view_w, int view_h)
{
	const int unitScale = GetUnitScale();
	const int unitDrawSize = unitScale * 8;
	int cnt_x = view_w / unitDrawSize + 1;
	int cnt_y = view_h / unitDrawSize + 1;

	int cx = map_sx * unitScale;
	int cy = map_sy * unitScale;
	
	int draw_sx = (cx / unitDrawSize) * unitDrawSize - map_sx * unitScale - 1;
	int draw_sy = (cy / unitDrawSize) * unitDrawSize - map_sy * unitScale - 1;

	for(int x = 0; x < cnt_x; x++)
	{
		POINT p;
		MoveToEx(dc, draw_sx + x * unitDrawSize, draw_sy, &p);
		LineTo(dc,   draw_sx + x * unitDrawSize, draw_sy + view_h + unitDrawSize);
	}
	
	for(int y = 0; y < cnt_y; y++)
	{
		POINT p;
		MoveToEx(dc, draw_sx,                           draw_sy + y * unitDrawSize, &p);
		LineTo(dc,   draw_sx + view_w + unitDrawSize, draw_sy + y * unitDrawSize);
	}
}

void DrawMapUnit(SubMap *pMap, HDC dc, int sx, int sy, int w, int h)
{
	if(pMap==NULL) return;
	const int unitScale = GetUnitScale();
	const int unitDrawSize = unitScale * 8;

	HBRUSH brMonster = CreateSolidBrush(RGB(140, 140, 140));
	if (brMonster == NULL) return;
	HBRUSH brOld = (HBRUSH)SelectObject(dc, brMonster);
	SetBkMode(dc, TRANSPARENT);
	SetTextColor(dc, RGB(255, 255, 255));

	// Legacy font setup removed

	DWORD m_color = RGB(255, 0, 0);
	DWORD p_color = RGB(0, 0, 255);
	DWORD n_color = RGB(255,255, 0);
	DWORD i_color = RGB(0, 255, 0);

	std::vector<Point> activeCells;
	pMap->SnapshotActiveEyeshotCells(activeCells);
	for (const Point& cell : activeCells)
	{
		int cx = (cell.x * 8 - sx) * unitScale;
		int cy = (cell.y * 8 - sy) * unitScale;
		Rectangle(dc, cx, cy, cx + unitDrawSize - 1, cy + unitDrawSize - 1);
	}

	std::vector<SubMap::EntitySnapshotEntry> entities;
	pMap->SnapshotAllEntities(entities);
	for (const SubMap::EntitySnapshotEntry& entry : entities)
	{
		Entity* pObj = g_pGameApp ? g_pGameApp->IsValidEntity(entry.ulID, entry.lHandle) : entry.pEntity;
		if (!pObj)
			continue;

		int mx = pObj->GetShape().centre.x;
		int my = pObj->GetShape().centre.y;
		int x = (mx / 100 - sx) * unitScale + 1;
		int y = (my / 100 - sy) * unitScale + 1;

		DWORD dwColor = 0;
		if (CCharacter* pCha = pObj->IsCharacter())
		{
			dwColor = pCha->IsPlayerCha() ? p_color : m_color;
			if (pObj->IsNpc())
				dwColor = n_color;
		}
		else if (pObj->IsItem())
		{
			dwColor = i_color;
		}

		if(IsMouseLocation(mx / 100, my / 100)) TextOut(dc, x, y, pObj->GetName(), (int)strlen(pObj->GetName()));

		SetPixel(dc, x, y, dwColor);
		SetPixel(dc, x + 1, y, dwColor);
		SetPixel(dc, x, y + 1, dwColor);
		SetPixel(dc, x + 1, y + 1, dwColor);
	}
	SelectObject(dc, brOld);
	DeleteObject(brMonster);
}

static LONG  g_lLastMouseX    = 0;
static LONG  g_lLastMouseY    = 0;
static long  g_lLastViewAtMapX = 0;
static long  g_lLastViewAtMapY = 0;
static BOOL	 g_bDragMap         = FALSE;

BOOL CALLBACK MapDlgProc(HWND hwndDlg, UINT uMsg, WPARAM wParam, LPARAM lParam)
{
    switch(uMsg)
    {
		case WM_INITDIALOG:
		{
			break;
		}
		case WM_LBUTTONDOWN:
		{
			POINT p{};
			if (!GetCursorPos(&p))
				break;
			g_lLastMouseX     = p.x;
			g_lLastMouseY     = p.y;
			g_lLastViewAtMapX = g_lViewAtMapX;
			g_lLastViewAtMapY = g_lViewAtMapY;
			g_bDragMap         = TRUE;
			break;
		}
		case WM_LBUTTONUP:
		{
			g_bDragMap = FALSE;
			break;
		}
		case WM_MOUSEMOVE:
		{
			if(g_bDragMap)
			{
				POINT p{};
				if (!GetCursorPos(&p))
					break;
				g_lViewAtMapX = g_lLastViewAtMapX - (p.x - g_lLastMouseX);
				g_lViewAtMapY = g_lLastViewAtMapY - (p.y - g_lLastMouseY);
				if(g_lViewAtMapX < 0) g_lViewAtMapX = 0;
				if(g_lViewAtMapY < 0) g_lViewAtMapY = 0;
				if(g_bShowView) InvalidateRect(g_MapView, NULL, FALSE);
			}
			break;
		}
		case WM_PAINT:
        {
            HDC hdc; PAINTSTRUCT ps;
			hdc = BeginPaint(hwndDlg, &ps);
			
			if(g_bShowView)
			{
				HBRUSH brMonster = CreateSolidBrush(RGB(100, 100, 88));
				if (brMonster)
				{
					HBRUSH brOld = (HBRUSH)SelectObject(hdc, brMonster);
					RECT rc; GetClientRect(hwndDlg, &rc);

					FillRect(hdc, &rc, brMonster);
					int w = rc.right - rc.left;
					int h = rc.bottom - rc.top;

					DrawMgrUnit(hdc, g_lViewAtMapX, g_lViewAtMapY, w, h);
					SubMap* pDebugMap = nullptr;
					if (g_pGameApp)
					{
						CMapRes* pMapRes = g_pGameApp->GetMap(0);
						if (pMapRes)
							pDebugMap = pMapRes->GetCopy(0);
					}
					if (pDebugMap)
						DrawMapUnit(pDebugMap, hdc, g_lViewAtMapX, g_lViewAtMapY, w, h);

					SelectObject(hdc, brOld);
					DeleteObject(brMonster);
				}
			}
			EndPaint(hwndDlg, &ps);
			break;
        }
	}
	return FALSE;
}

void CreateMainDialog(HINSTANCE hInst, HWND hParent)
{
    g_SysDlg = CreateDialog(hInst, MAKEINTRESOURCE(IDD_DLG_MAIN), hParent, DlgProc);
    if (!g_SysDlg) return;
    ShowWindow(g_SysDlg, SW_SHOW);
	/*std::string	strCaption = "KOPOL-GS(Ver1.30-7)";
	strCaption += "[";
	strCaption += __DATE__;
	strCaption += " ";
	strCaption += __TIME__;
	strCaption += "]"; */
	SetWindowText(g_SysDlg, "GameServer");
	
	g_ReportView = CreateDialog(hInst, MAKEINTRESOURCE(IDD_REPORT_VIEW), g_SysDlg, ReportDlgProc);
	if (g_ReportView) ShowWindow(g_ReportView, SW_SHOW);

	g_MapView = CreateDialog(hInst, MAKEINTRESOURCE(IDD_MAP_VIEW), g_SysDlg, MapDlgProc);
	if (g_MapView)
	{
		ShowWindow(g_MapView, SW_SHOW);
		SetWindowPos(g_MapView, NULL, 65, 340, 0,0, SWP_NOSIZE);
	}
}

void MapReport()
{
	if (g_bShowView && g_MapView)
		InvalidateRect(g_MapView, NULL, FALSE);
}

void SystemReport(DWORD dwTimeParam)
{
	if (!g_pGameApp)
		return;

	g_pGameApp->HandleLogList();

	static DWORD dwLastReportTime = 0;
	if (!g_SysDlg || !g_ReportView)
		return;
	if(dwLastReportTime != 0 && dwTimeParam - dwLastReportTime < 1000)
		return;

	HWND hRunFlag   = GetDlgItem(g_ReportView, IDC_RUNFLAG);
	char szInfo[64];
	if (_snprintf_s(szInfo, sizeof(szInfo), _TRUNCATE, "%d", g_pGameApp->m_dwRunStep) < 0) szInfo[0] = '\0';
	if(hRunFlag) SetWindowText(hRunFlag, szInfo);

	if(g_bShowView) InvalidateRect(g_MapView, NULL, FALSE);
	
	if(dwLastReportTime==0) // 
	{
		HWND hDB = GetDlgItem(g_ReportView, IDC_GAMEDB);
		if(hDB)
		{
			if(game_db.m_bInitOK)	SetWindowText(hDB, "ok");
			else					SetWindowText(hDB, "fail");
		}
		
		HWND hMapList = GetDlgItem(g_ReportView, IDC_MAP_LIST);
		char szText[128];
		for(size_t i = 0; i < g_Config.m_mapList.size(); i++)
		{
			bool bOK = (i < g_Config.m_mapOK.size() && g_Config.m_mapOK[i]);
			if (bOK)
			{
				if (_snprintf_s(szText, sizeof(szText), _TRUNCATE, "%-12s   ok", g_Config.m_mapList[i].c_str()) < 0) szText[0] = '\0';
			}
			else
			{
				if (_snprintf_s(szText, sizeof(szText), _TRUNCATE, "%-12s fail", g_Config.m_mapList[i].c_str()) < 0) szText[0] = '\0';
			}
			if (hMapList) SendMessage(hMapList, LB_ADDSTRING, 0, (LPARAM)szText);
		}
	}
	
	dwLastReportTime = dwTimeParam;

	HWND hFPS       = GetDlgItem(g_ReportView, IDC_FPS);
	HWND hLoop      = GetDlgItem(g_ReportView, IDC_LOOP);
	HWND hChaCnt    = GetDlgItem(g_ReportView, IDC_ACTIVEOBJ);
	HWND hPlayerCnt = GetDlgItem(g_ReportView, IDC_PLAYER);
	HWND hActiveUnit= GetDlgItem(g_ReportView, IDC_ACTIVEOUNIT);
	HWND hPKCnt     = GetDlgItem(g_ReportView, IDC_PK_CNT);
	HWND hDBLogLeft = GetDlgItem(g_ReportView, IDC_DBLOG_LEFT);
	HWND hPerLogCnt = GetDlgItem(g_ReportView, IDC_PERLOGCNT);

	char szFPS[64];
	if (_snprintf_s(szFPS, sizeof(szFPS), _TRUNCATE, "%d", g_pGameApp->m_dwFPS) < 0) szFPS[0] = '\0';
	if(hFPS) SetWindowText(hFPS, szFPS);
	if (_snprintf_s(szFPS, sizeof(szFPS), _TRUNCATE, "%d", g_pGameApp->m_dwRunCnt) < 0) szFPS[0] = '\0';
	if(hLoop) SetWindowText(hLoop, szFPS);
	if (_snprintf_s(szFPS, sizeof(szFPS), _TRUNCATE, "%d", g_pGameApp->m_dwChaCnt) < 0) szFPS[0] = '\0';
	if(hChaCnt) SetWindowText(hChaCnt, szFPS);
	if (_snprintf_s(szFPS, sizeof(szFPS), _TRUNCATE, "%d", g_pGameApp->m_dwPlayerCnt) < 0) szFPS[0] = '\0';
	if(hPlayerCnt) SetWindowText(hPlayerCnt, szFPS);
	if (_snprintf_s(szFPS, sizeof(szFPS), _TRUNCATE, "%d", g_pGameApp->m_dwActiveMgrUnit) < 0) szFPS[0] = '\0';
	if(hActiveUnit) SetWindowText(hActiveUnit, szFPS);
	if (_snprintf_s(szFPS, sizeof(szFPS), _TRUNCATE, "%d", g_pGameApp->m_dwRunStep) < 0) szFPS[0] = '\0';
	if(hRunFlag) SetWindowText(hRunFlag, szFPS);
	if (_snprintf_s(szFPS, sizeof(szFPS), _TRUNCATE, "%d", g_pGameApp->GetLogLeft()) < 0) szFPS[0] = '\0';
	if(hDBLogLeft) SetWindowText(hDBLogLeft, szFPS);
	if (_snprintf_s(szFPS, sizeof(szFPS), _TRUNCATE, "%d", g_pGameApp->GetPerLogCnt()) < 0) szFPS[0] = '\0';
	if(hPerLogCnt) SetWindowText(hPerLogCnt, szFPS);

	
	char szText[128];
	
	if(rand()%2==0)
	{
		CMapRes *pCMap = g_pGameApp->FindMapByName("teampk");
		if(pCMap)
		{
			// 
			HWND hPKList = GetDlgItem(g_ReportView, IDC_PK_LIST);
			if (hPKList)
			{
				SendMessage(hPKList, LB_RESETCONTENT, 0, 0);
				if (_snprintf_s(szText, sizeof(szText), _TRUNCATE, RES_STRING(GM_SYSTEMDIALOG_CPP_00001)) < 0) szText[0] = '\0';
				SendMessage(hPKList, LB_ADDSTRING, 0, (LPARAM)szText);
			}

			// 
			pCMap->BeginGetUsedCopy();
			SubMap *pCMapCopy;
			int nPKCnt = 0;
			int nPlayerCnt = 0;
			while (pCMapCopy = pCMap->GetNextUsedCopy())
			{
				int nNum = pCMapCopy->GetPlayerNum();
				if (_snprintf_s(szText, sizeof(szText), _TRUNCATE, "[%d]     %d", pCMapCopy->GetCopyNO(), nNum) < 0) szText[0] = '\0';
				if (hPKList) SendMessage(hPKList, LB_ADDSTRING, 0, (LPARAM)szText);
				nPKCnt++;
				nPlayerCnt+=nNum;
			}
			if (_snprintf_s(szFPS, sizeof(szFPS), _TRUNCATE, "%d :%d", nPKCnt, nPlayerCnt) < 0) szFPS[0] = '\0';
			if(hPKCnt) SetWindowText(hPKCnt, szFPS); // 
		}
	}

	HWND hGateList = GetDlgItem(g_ReportView, IDC_GATE_LIST);
	if (hGateList) SendMessage(hGateList, LB_RESETCONTENT, 0, 0);
	int nGateCnt = (g_Config.m_nGateCnt < MAX_GATE) ? g_Config.m_nGateCnt : MAX_GATE;
	for(int i = 0; i < nGateCnt; i++)
	{
		if(ISVALIDGATE(i))
		{
			if (_snprintf_s(szText, sizeof(szText), _TRUNCATE, "%-16sconnected", g_Config.m_szGateIP[i]) < 0) szText[0] = '\0';
		}
		else
		{
			if (_snprintf_s(szText, sizeof(szText), _TRUNCATE, "%-16stry......", g_Config.m_szGateIP[i]) < 0) szText[0] = '\0';
		}
		if (hGateList) SendMessage(hGateList, LB_ADDSTRING, 0, (LPARAM)szText);
	}

	HWND hMapXY = GetDlgItem(g_SysDlg, IDC_MAPXY);
	if (_snprintf_s(szFPS, sizeof(szFPS), _TRUNCATE, "%d  %d", g_lViewAtMapX, g_lViewAtMapY) < 0) szFPS[0] = '\0';
	if (hMapXY) SetWindowText(hMapXY, szFPS);

	POINT p{};
	RECT rc;
	if (GetCursorPos(&p) && g_MapView && GetWindowRect(g_MapView, &rc))
	{
		const int unitScale = GetUnitScale();
		g_lMouseAtMapX = (p.x - rc.left) / unitScale + g_lViewAtMapX;
		g_lMouseAtMapY = (p.y - rc.top)  / unitScale + g_lViewAtMapY;
	}
	else
	{
		g_lMouseAtMapX = g_lViewAtMapX;
		g_lMouseAtMapY = g_lViewAtMapY;
	}
	
	if(g_lMouseAtMapX < 0) g_lMouseAtMapX = 0;
	if(g_lMouseAtMapY < 0) g_lMouseAtMapY = 0;

	HWND hMouseXY = GetDlgItem(g_SysDlg, IDC_MOUSEXY);
	if (_snprintf_s(szFPS, sizeof(szFPS), _TRUNCATE, "%d  %d", g_lMouseAtMapX, g_lMouseAtMapY) < 0) szFPS[0] = '\0';
	if (hMouseXY) SetWindowText(hMouseXY, szFPS);

}

#else

HWND g_SysDlg = NULL;
long g_lViewAtMapX = 0;
long g_lViewAtMapY = 0;
long g_lMouseAtMapX = 0;
long g_lMouseAtMapY = 0;

void CreateMainDialog(HINSTANCE hInst, HWND hParent)
{
	(void)hInst;
	(void)hParent;
}

void SystemReport(DWORD dwTimeParam)
{
	(void)dwTimeParam;
	if (g_pGameApp)
		g_pGameApp->HandleLogList();
}

void MapReport()
{
}

#endif
