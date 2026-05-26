#include "stdafx.h"
#include "Character.h"
#include "SubMap.h"
#include "NPC.h"

//--------------------------------------------------------
//                   AI
//--------------------------------------------------------

void CCharacter::SrcFightTar(CFightAble *pTar, dbc::Short sSkillID)
{
	if (!pTar)
		return;
	Cmd_BeginSkillByEntity(sSkillID, pTar->GetID(), pTar->GetHandle());
}
