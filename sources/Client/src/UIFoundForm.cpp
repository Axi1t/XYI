
#include "stdafx.h"
#include "UIFoundForm.h"
#include "uiformmgr.h"
#include "UIGoodsGrid.h"
#include "uiEquipForm.h"
#include "uiItemCommand.h"
#include "uinpctalkform.h"
#include "uiprogressbar.h"
#include "NetProtocol.h"
#include "packetCmd.h"
#include "GameApp.h"

using namespace std;

namespace GUI
{
    namespace
    {
        const int DICE_COUNT = 6;

        int _GetDiceIndex(const char* num)
        {
            if(!num)
            {
                return -1;
            }

            int index = atoi(num) - 1;
            return (index >= 0 && index < DICE_COUNT) ? index : -1;
        }

        void _SetDiceVisible(CImage* dice[], int index, bool isShow)
        {
            if(index >= 0 && index < DICE_COUNT && dice[index])
            {
                dice[index]->SetIsShow(isShow);
            }
        }

        void _LogFoundInitMissing(const char* name)
        {
            char msg[96] = {0};
            if(name && name[0])
            {
                _snprintf_s(msg, sizeof(msg), sizeof(msg) - 1, "frmFound::%s not found.", name);
            }
            else
            {
                _snprintf_s(msg, sizeof(msg), sizeof(msg) - 1, "frmFound not found.");
            }
            g_logManager.InternalLog(LogLevel::Debug, "common", msg);
        }
    }

    CFoundMgr::CFoundMgr()
    {
        frmFound = NULL;
        btnForgeYes = NULL;
        btnForgeBig = NULL;
        btnForgeSmall = NULL;
        proFound = NULL;
        m_dwLastTickCount = 0;
        sTime = 0;
        bRnd = false;
        bLock = false;

        for(int i = 0; i < FOUND_COUNT; i++)
        {
            cmdFound[i] = NULL;
            iFoundPos[i] = NO_USE;
        }

        for(int i = 0; i < DICE_COUNT; i++)
        {
            Dice1[i] = NULL;
            Dice2[i] = NULL;
            Dice3[i] = NULL;
        }
    }

    CFoundMgr::~CFoundMgr()
    {
    }

    void CFoundMgr::ShowFoundForm(bool bShow/* = true*/)
    {
        if(!frmFound)
        {
            return;
        }

        if(frmFound->GetIsShow())
        {
            return;
        }
        if(bShow)
        {
            if(!proFound || !btnForgeYes || !btnForgeBig || !btnForgeSmall)
            {
                return;
            }

            bLock = false;
            bRnd = false;
            ClearCommand();
            ResetDice();
            int rnd = 0;
            rnd = rand() % 6;
            _SetDiceVisible(Dice1, rnd, true);
            rnd = rand() % 6;
            _SetDiceVisible(Dice2, rnd, true);
            rnd = rand() % 6;
            _SetDiceVisible(Dice3, rnd, true);
            btnForgeYes->SetIsEnabled(false);
            btnForgeBig->SetIsEnabled(false);
            btnForgeSmall->SetIsEnabled(false);
            frmFound->Show();
        }
        else
        {
            if(!bLock)
            {
                frmFound->Hide();
            }
        }
    }

    void CFoundMgr::CheckResult(short sRet, const char* num1, const char* num2, const char* num3)
    {
        g_stUIFound.bRnd = false;
        g_stUIFound.bLock = false;
        int num[3] = {-1, -1, -1};
        num[0] = _GetDiceIndex(num1);
        num[1] = _GetDiceIndex(num2);
        num[2] = _GetDiceIndex(num3);
        g_stUIFound.ResetDice();
        _SetDiceVisible(g_stUIFound.Dice1, num[0], true);
        _SetDiceVisible(g_stUIFound.Dice2, num[1], true);
        _SetDiceVisible(g_stUIFound.Dice3, num[2], true);

        CItemRecord*    pCItemRec = NULL;
        CItemCommand*   pItemCommand = NULL;
        ClearCommand(true);
        auto* pGoodsGrid = g_stUIEquip.GetGoodsGrid();
        if(pGoodsGrid && sRet >= 0)
        {
            pItemCommand = dynamic_cast<CItemCommand*>(pGoodsGrid->GetItem(sRet));
            if(pItemCommand)
            {
                PushItem(6, *pItemCommand, true);
            }
        }
		CItemCommand* pAttrCommand = NULL;
		if(cmdFound[1])
		{
			pAttrCommand = dynamic_cast<CItemCommand*>(cmdFound[1]->GetCommand());
		}
		if(pGoodsGrid && iFoundPos[1] != NO_USE && pGoodsGrid->GetItem(iFoundPos[1]))
		{
			for(int i = 0; i < (FOUND_COUNT - 1); i++)
			{
				if(NO_USE != iFoundPos[i])
				{
					pItemCommand = dynamic_cast<CItemCommand*>(pGoodsGrid->GetItem(iFoundPos[i]));
					if(pItemCommand)
					{
						if(3 == i)
						{
							if(!pAttrCommand)
							{
								continue;
							}
							int iItem = pAttrCommand->GetData().GetInstAttr(ITEMATTR_VAL_STR);
							if(pItemCommand->GetItemInfo()->lID == iItem)
							{
								PushItem(i, *pItemCommand, true);
							}
						}
						else if(4 == i)
						{
							if(!pAttrCommand)
							{
								continue;
							}
							int iItem = pAttrCommand->GetData().GetInstAttr(ITEMATTR_VAL_CON);
							if(pItemCommand->GetItemInfo()->lID == iItem)
							{
								PushItem(i, *pItemCommand, true);
							}
						}
						else if(5 == i)
						{
							if(!pAttrCommand)
							{
								continue;
							}
							int iItem = pAttrCommand->GetData().GetInstAttr(ITEMATTR_VAL_DEX);
							if(pItemCommand->GetItemInfo()->lID == iItem)
							{
								PushItem(i, *pItemCommand, true);
							}
						}
						else
						{
							PushItem(i, *pItemCommand, true);
						}
					}
					else
					{
						iFoundPos[i] = NO_USE;
					}
				}
			}
		}
        if(btnForgeYes)
        {
            btnForgeYes->SetIsEnabled(true);
        }
        if(btnForgeBig)
        {
            btnForgeBig->SetIsEnabled(true);
        }
        if(btnForgeSmall)
        {
            btnForgeSmall->SetIsEnabled(true);
        }
    }

    void CFoundMgr::StartTime(short time)
    {
        if(!time)
        {
            bLock = false;
            if(btnForgeYes)
            {
                btnForgeYes->SetIsEnabled(true);
            }
            if(btnForgeBig)
            {
                btnForgeBig->SetIsEnabled(true);
            }
            if(btnForgeSmall)
            {
                btnForgeSmall->SetIsEnabled(true);
            }
            return;
        }

        if(!proFound)
        {
            return;
        }

        sTime = time * 1000;
        proFound->SetRange(0.0f, (float)sTime);
        bRnd = true;
        proFound->Start(sTime);
    }


    int CFoundMgr::GetComIndex(COneCommand* oneCommand)
    {
        for (int i =0; i < FOUND_COUNT; i++)
        {
		    if (cmdFound[i] == oneCommand)
			    return i;
        }
	    return -1;
    }

    void CFoundMgr::DragToEquipGrid(int index)
    {
        PopItem(index);
    }

    bool CFoundMgr::Init()
    {
        frmFound = NULL;
        btnForgeYes = NULL;
        btnForgeBig = NULL;
        btnForgeSmall = NULL;
        proFound = NULL;
        bRnd = false;
        bLock = false;
        for(int i = 0; i < FOUND_COUNT; i++)
        {
            cmdFound[i] = NULL;
            iFoundPos[i] = NO_USE;
        }
        for(int i = 0; i < DICE_COUNT; i++)
        {
            Dice1[i] = NULL;
            Dice2[i] = NULL;
            Dice3[i] = NULL;
        }

        CFormMgr &mgr = CFormMgr::s_Mgr;

        frmFound = mgr.Find("frmFound");
        if(!frmFound)
        {
            _LogFoundInitMissing(NULL);
            return false;
        }

        proFound = dynamic_cast<CProgressBar*>(frmFound->Find("proFound"));
        if(!proFound)
        {
            _LogFoundInitMissing("proFound");
            return false;
        }
        proFound->evtTimeArrive = _ProTimeArriveEvt;

        btnForgeYes = dynamic_cast<CTextButton*>(frmFound->Find("btnForgeYes"));
        if(!btnForgeYes)
        {
            _LogFoundInitMissing("btnForgeYes");
            return false;
        }
        btnForgeYes->SetIsEnabled(false);

        btnForgeBig = dynamic_cast<CTextButton*>(frmFound->Find("btnBigBig"));
        if(!btnForgeBig)
        {
            _LogFoundInitMissing("btnBigBig");
            return false;
        }
        btnForgeBig->SetIsEnabled(false);

        btnForgeSmall = dynamic_cast<CTextButton*>(frmFound->Find("btnSmallSmall"));
        if(!btnForgeSmall)
        {
            _LogFoundInitMissing("btnSmallSmall");
            return false;
        }
        btnForgeSmall->SetIsEnabled(false);

        char buff[32] = {0};
        for(int i = 0; i < FOUND_COUNT; i++)
        {
            _snprintf_s(buff, sizeof(buff), sizeof(buff) - 1, "cmdItemBase%i", (i+1));
            cmdFound[i] = dynamic_cast<COneCommand*>(frmFound->Find(buff));
            if(!cmdFound[i])
            {
                _LogFoundInitMissing(buff);
                return false;
            }
            iFoundPos[i] = NO_USE;
        }

        cmdFound[0]->evtBeforeAccept = _evtDragItemBase1;
        cmdFound[1]->evtBeforeAccept = _evtDragItemBase2;
        cmdFound[2]->evtBeforeAccept = _evtDragItemBase3;
        cmdFound[3]->evtBeforeAccept = _evtDragItemBase4;
        cmdFound[4]->evtBeforeAccept = _evtDragItemBase5;
        cmdFound[5]->evtBeforeAccept = _evtDragItemBase6;

        for(int i = 0; i < 6; i++)
        {
            _snprintf_s(buff, sizeof(buff), sizeof(buff) - 1, "imgShaiZi1_%i", (i+1));
            Dice1[i] = dynamic_cast<CImage*>(frmFound->Find(buff));
            if(!Dice1[i])
            {
                _LogFoundInitMissing(buff);
                return false;
            }
            _snprintf_s(buff, sizeof(buff), sizeof(buff) - 1, "imgShaiZi2_%i", (i+1));
            Dice2[i] = dynamic_cast<CImage*>(frmFound->Find(buff));
            if(!Dice2[i])
            {
                _LogFoundInitMissing(buff);
                return false;
            }
            _snprintf_s(buff, sizeof(buff), sizeof(buff) - 1, "imgShaiZi3_%i", (i+1));
            Dice3[i] = dynamic_cast<CImage*>(frmFound->Find(buff));
            if(!Dice3[i])
            {
                _LogFoundInitMissing(buff);
                return false;
            }
        }

        frmFound->evtClose = _evtCloseFound;
        frmFound->evtEntrustMouseEvent = _evtbtnForgeYes;
        frmFound->SetIsEscClose(true);

        srand(g_pGameApp->GetCurTick());

        bRnd = false;
        bLock = false;
        return true;
    }

    void CFoundMgr::CloseForm()
    {
    }

    void CFoundMgr::ClearCommand(bool bRetry/* = false*/)
    {
        if(bLock || !proFound)
        {
            return;
        }
        for(int i = 0; i < FOUND_COUNT; i++)
        {
            PopItem(i, bRetry);
        }
        if(proFound->IsRuning())
        {
            proFound->Start(0);
        }
        proFound->SetPosition(0.0f);
    }

    void CFoundMgr::PopItem(int iIndex, bool bRetry/* = false*/)
    {
        if(iIndex < 0 || iIndex >= FOUND_COUNT || !cmdFound[iIndex])
        {
            return;
        }

        //  
        if(bLock)
        {
            return;
        }
        // CmdItemItemPushItem()new
		CItemCommand* pItemCommand =  dynamic_cast<CItemCommand*>(cmdFound[iIndex]->GetCommand());
		if (! pItemCommand)
            return;

		cmdFound[iIndex]->DelCommand();	// delete Item

		// Item
		auto* pGoodsGrid = g_stUIEquip.GetGoodsGrid();
		CCommandObj* pItem = NULL;
		if(pGoodsGrid && iFoundPos[iIndex] != NO_USE)
		{
			pItem = pGoodsGrid->GetItem(iFoundPos[iIndex]);
		}
		if (pItem && (6 != iIndex))
		{
			pItem->SetIsValid(true);
		}

		// Item
        if(!bRetry)
        {
		    iFoundPos[iIndex] = NO_USE;
        }
    }
    
    void CFoundMgr::PushItem(int iIndex, CItemCommand& rItem, bool bRetry/* = false*/)
    {
        if(iIndex < 0 || iIndex >= FOUND_COUNT || !cmdFound[iIndex])
        {
            return;
        }

        //  
        if(bLock)
        {
            return;
        }
        // 
		if(! rItem.GetIsValid())
		{
			return;
		}

		// CmdItem
		CItemCommand* pItemCommand =  dynamic_cast<CItemCommand*>(cmdFound[iIndex]->GetCommand());
		if (pItemCommand)
		{
			PopItem(iIndex);
		}

        // Item
        if(!bRetry)
        {
            auto* pGoodsGrid = g_stUIEquip.GetGoodsGrid();
            if(!pGoodsGrid)
            {
                return;
            }
            iFoundPos[iIndex] = pGoodsGrid->GetDragIndex();
        }

        if(6 != iIndex)
        {
		    // Item
		    rItem.SetIsValid(false);
        }

		// ItemCmdnewPopItem()
		CItemCommand* pItemCmd = new CItemCommand(rItem);
		pItemCmd->SetIsValid(true);
		cmdFound[iIndex]->AddCommand(pItemCmd);

		SetFoundUI();
    }

    void CFoundMgr::SetFoundUI()
    {
        if(btnForgeYes)
        {
            btnForgeYes->SetIsEnabled(true);
        }
        if(btnForgeBig)
        {
            btnForgeBig->SetIsEnabled(true);
        }
        if(btnForgeSmall)
        {
            btnForgeSmall->SetIsEnabled(true);
        }
    }

    void CFoundMgr::FrameMove(DWORD dwTime)
    {
        if(bRnd)
        {
            static char buff[16] = {0};
            if(frmFound && frmFound->GetIsShow())
		    {
			    DWORD dwCurrTickCount = g_pGameApp->GetCurTick();

			    if(dwCurrTickCount - m_dwLastTickCount > ERNIE_SPEED)
			    {
				    m_dwLastTickCount = dwCurrTickCount;

                    int rnd = 0;
                    ResetDice();
                    rnd = rand() % 6;
                    _SetDiceVisible(Dice1, rnd, true);
                    rnd = rand() % 6;
                    _SetDiceVisible(Dice2, rnd, true);
                    rnd = rand() % 6;
                    _SetDiceVisible(Dice3, rnd, true);
			    }
		    }
        }
    }

    void CFoundMgr::ResetDice()
    {
        for(int i = 0; i < DICE_COUNT; i++)
        {
            _SetDiceVisible(Dice1, i, false);
            _SetDiceVisible(Dice2, i, false);
            _SetDiceVisible(Dice3, i, false);
        }
    }

    void CFoundMgr::_evtbtnForgeYes(CCompent *pSender, int nMsgType, int x, int y, DWORD dwKey)
    {
        if(!pSender)
        {
            return;
        }
        string szName = pSender->GetName();
        if(szName == "btnForgeYes")
        {
            if(g_stUIFound.btnForgeYes)
            {
                g_stUIFound.btnForgeYes->SetIsEnabled(false);
            }
            //CS_LifeSkill(2, g_stUINpcTalk.GetNpcId());
            CS_Found(g_stUINpcTalk.GetNpcId(), g_stUIFound.iFoundPos, (FOUND_COUNT - 1), 1, true);
            g_stUIFound.bLock = true;
        }
        else if(szName == "btnBigBig")
        {
            if(g_stUIFound.proFound && g_stUIFound.proFound->IsRuning())
            {
                float pos = g_stUIFound.proFound->GetPosition();
                g_stUIFound.proFound->Start(0);
                g_stUIFound.proFound->SetPosition(pos);
                CS_Found(g_stUINpcTalk.GetNpcId(), g_stUIFound.iFoundPos, (FOUND_COUNT - 1), 1);
            }
        }
        else if(szName == "btnSmallSmall")
        {
            if(g_stUIFound.proFound && g_stUIFound.proFound->IsRuning())
            {
                float pos = g_stUIFound.proFound->GetPosition();
                g_stUIFound.proFound->Start(0);
                g_stUIFound.proFound->SetPosition(pos);
                CS_Found(g_stUINpcTalk.GetNpcId(), g_stUIFound.iFoundPos, (FOUND_COUNT - 1), 0);
            }
        }
    }

    void CFoundMgr::_evtCloseFound(CForm* pForm, bool& IsClose)
    {
        if(g_stUIFound.bLock)
        {
            IsClose = true;
            return;
        }
        g_stUIFound.ClearCommand();
        CS_UnlockCharacter();
    }

    void CFoundMgr::_ProTimeArriveEvt(CGuiData *pSender)
    {
        CS_Found(g_stUINpcTalk.GetNpcId(), g_stUIFound.iFoundPos, (FOUND_COUNT - 1), (short)(rand() % 2));
    }

    void CFoundMgr::_evtDragItemBase1(CGuiData *pSender,CCommandObj* pItem,bool& isAccept)
    {
        if(!g_stUIFound.cmdFound[1] || !g_stUIFound.cmdFound[1]->GetCommand())
        {
            g_pGameApp->MsgBox(g_oLangRec.GetString(896));
            return;
        }
        CItemCommand* pItemCommand =  dynamic_cast<CItemCommand*>(pItem);
		if( !pItemCommand || !pItemCommand->GetIsValid())
            return;
        if(pItemCommand->GetItemInfo()->sType != 59)
        {
            return;
        }

        CGoodsGrid* pGood = dynamic_cast<CGoodsGrid*>(CDrag::GetParent());
        if( pGood != g_stUIEquip.GetGoodsGrid() )
            return;
        g_stUIFound.PushItem(0, *pItemCommand);
    }

    void CFoundMgr::_evtDragItemBase2(CGuiData *pSender,CCommandObj* pItem,bool& isAccept)
    {
        CItemCommand* pItemCommand =  dynamic_cast<CItemCommand*>(pItem);
		if( !pItemCommand || !pItemCommand->GetIsValid())
            return;
        if(pItemCommand->GetItemInfo()->lID != 2301)
        {
            return;
        }

        CGoodsGrid* pGood = dynamic_cast<CGoodsGrid*>(CDrag::GetParent());
        if( pGood != g_stUIEquip.GetGoodsGrid() )
            return;
        g_stUIFound.PushItem(1, *pItemCommand);
    }

    void CFoundMgr::_evtDragItemBase3(CGuiData *pSender,CCommandObj* pItem,bool& isAccept)
    {
        if(!g_stUIFound.cmdFound[1] || !g_stUIFound.cmdFound[1]->GetCommand())
        {
            g_pGameApp->MsgBox(g_oLangRec.GetString(896));
            return;
        }
        CItemCommand* pItemCommand =  dynamic_cast<CItemCommand*>(pItem);
		if( !pItemCommand || !pItemCommand->GetIsValid())
            return;
        if(pItemCommand->GetItemInfo()->lID != 1069)
        {
            return;
        }

        CGoodsGrid* pGood = dynamic_cast<CGoodsGrid*>(CDrag::GetParent());
        if( pGood != g_stUIEquip.GetGoodsGrid() )
            return;
        g_stUIFound.PushItem(2, *pItemCommand);
    }

    void CFoundMgr::_evtDragItemBase4(CGuiData *pSender,CCommandObj* pItem,bool& isAccept)
    {
        //  1
        if(!g_stUIFound.cmdFound[1] || !g_stUIFound.cmdFound[1]->GetCommand())
        {
            g_pGameApp->MsgBox(g_oLangRec.GetString(896));
            return;
        }
        CItemCommand* pItemCommand =  dynamic_cast<CItemCommand*>(pItem);
		if( !pItemCommand || !pItemCommand->GetIsValid())
            return;
        CItemCommand* pAttrCommand = dynamic_cast<CItemCommand*>(g_stUIFound.cmdFound[1]->GetCommand());
        if(!pAttrCommand)
        {
            return;
        }
        int iItem = pAttrCommand->GetData().GetInstAttr(ITEMATTR_VAL_STR);
        if(pItemCommand->GetItemInfo()->lID != iItem)
        {
            return;
        }

        CGoodsGrid* pGood = dynamic_cast<CGoodsGrid*>(CDrag::GetParent());
        if( pGood != g_stUIEquip.GetGoodsGrid() )
            return;
        g_stUIFound.PushItem(3, *pItemCommand);
    }

    void CFoundMgr::_evtDragItemBase5(CGuiData *pSender,CCommandObj* pItem,bool& isAccept)
    {
        //  2
        if(!g_stUIFound.cmdFound[1] || !g_stUIFound.cmdFound[1]->GetCommand())
        {
            g_pGameApp->MsgBox(g_oLangRec.GetString(896));
            return;
        }
        CItemCommand* pItemCommand =  dynamic_cast<CItemCommand*>(pItem);
		if( !pItemCommand || !pItemCommand->GetIsValid())
            return;
        CItemCommand* pAttrCommand = dynamic_cast<CItemCommand*>(g_stUIFound.cmdFound[1]->GetCommand());
        if(!pAttrCommand)
        {
            return;
        }
        int iItem = pAttrCommand->GetData().GetInstAttr(ITEMATTR_VAL_CON);
        if(pItemCommand->GetItemInfo()->lID != iItem)
        {
            return;
        }

        CGoodsGrid* pGood = dynamic_cast<CGoodsGrid*>(CDrag::GetParent());
        if( pGood != g_stUIEquip.GetGoodsGrid() )
            return;
        g_stUIFound.PushItem(4, *pItemCommand);
    }

    void CFoundMgr::_evtDragItemBase6(CGuiData *pSender,CCommandObj* pItem,bool& isAccept)
    {
        //  3
        if(!g_stUIFound.cmdFound[1] || !g_stUIFound.cmdFound[1]->GetCommand())
        {
            g_pGameApp->MsgBox(g_oLangRec.GetString(896));
            return;
        }
        CItemCommand* pItemCommand =  dynamic_cast<CItemCommand*>(pItem);
		if( !pItemCommand || !pItemCommand->GetIsValid())
            return;
        CItemCommand* pAttrCommand = dynamic_cast<CItemCommand*>(g_stUIFound.cmdFound[1]->GetCommand());
        if(!pAttrCommand)
        {
            return;
        }
        int iItem = pAttrCommand->GetData().GetInstAttr(ITEMATTR_VAL_DEX);
        if(pItemCommand->GetItemInfo()->lID != iItem)
        {
            return;
        }

        CGoodsGrid* pGood = dynamic_cast<CGoodsGrid*>(CDrag::GetParent());
        if( pGood != g_stUIEquip.GetGoodsGrid() )
            return;
        g_stUIFound.PushItem(5, *pItemCommand);
    }
};
