#include "StdAfx.h"
#include "Tools.h"
#include <strstream> 

using namespace std;

string ConvertNumToChinese( int num )
{
	if( num==0 ) return g_oLangRec.GetString(421);

	char szNum[255] = { 0 };
	itoa( num, szNum, 10 );

	char szBuf[255] = { 0 };
    std::ostrstream str( szBuf, sizeof(szBuf) );

	const char* pszPos = szNum;
	if( *pszPos=='-' )
	{
		str << g_oLangRec.GetString(422);
		pszPos++;
	}

	static char szChinese[10][16];// = { g_oLangRec.GetString(421), g_oLangRec.GetString(423), g_oLangRec.GetString(424), g_oLangRec.GetString(425), g_oLangRec.GetString(426), g_oLangRec.GetString(427), g_oLangRec.GetString(428), g_oLangRec.GetString(429), g_oLangRec.GetString(430), g_oLangRec.GetString(431) };
	strncpy_s(szChinese[0], sizeof(szChinese[0]), g_oLangRec.GetString(421), _TRUNCATE);
	strncpy_s(szChinese[1], sizeof(szChinese[1]), g_oLangRec.GetString(423), _TRUNCATE);
	strncpy_s(szChinese[2], sizeof(szChinese[2]), g_oLangRec.GetString(424), _TRUNCATE);
	strncpy_s(szChinese[3], sizeof(szChinese[3]), g_oLangRec.GetString(425), _TRUNCATE);
	strncpy_s(szChinese[4], sizeof(szChinese[4]), g_oLangRec.GetString(426), _TRUNCATE);
	strncpy_s(szChinese[5], sizeof(szChinese[5]), g_oLangRec.GetString(427), _TRUNCATE);
	strncpy_s(szChinese[6], sizeof(szChinese[6]), g_oLangRec.GetString(428), _TRUNCATE);
	strncpy_s(szChinese[7], sizeof(szChinese[7]), g_oLangRec.GetString(429), _TRUNCATE);
	strncpy_s(szChinese[8], sizeof(szChinese[8]), g_oLangRec.GetString(430), _TRUNCATE);
	strncpy_s(szChinese[9], sizeof(szChinese[9]), g_oLangRec.GetString(431), _TRUNCATE);

	static char szHigh[8][16];// = { g_oLangRec.GetString(432), g_oLangRec.GetString(433), g_oLangRec.GetString(434), g_oLangRec.GetString(435), g_oLangRec.GetString(432), g_oLangRec.GetString(433), g_oLangRec.GetString(434), g_oLangRec.GetString(436) };
	strncpy_s(szHigh[0], sizeof(szHigh[0]), g_oLangRec.GetString(432), _TRUNCATE);
	strncpy_s(szHigh[1], sizeof(szHigh[1]), g_oLangRec.GetString(433), _TRUNCATE);
	strncpy_s(szHigh[2], sizeof(szHigh[2]), g_oLangRec.GetString(434), _TRUNCATE);
	strncpy_s(szHigh[3], sizeof(szHigh[3]), g_oLangRec.GetString(435), _TRUNCATE);
	strncpy_s(szHigh[4], sizeof(szHigh[4]), g_oLangRec.GetString(432), _TRUNCATE);
	strncpy_s(szHigh[5], sizeof(szHigh[5]), g_oLangRec.GetString(433), _TRUNCATE);
	strncpy_s(szHigh[6], sizeof(szHigh[6]), g_oLangRec.GetString(434), _TRUNCATE);
	strncpy_s(szHigh[7], sizeof(szHigh[7]), g_oLangRec.GetString(436), _TRUNCATE);
	
	char nChar = 0;
	int nZeroNum = 0;				
	bool IsBigMark = false;		// 
	int nHigh = 0;
	int nLen = 0;
	while( *pszPos )
	{
		nChar = *pszPos++;
		nLen = (int)strlen(pszPos);

		// ,
		if( nChar=='0' )
		{
			nZeroNum++;
			if( IsBigMark && (nLen==4 || nLen==8) )
			{
				str << szHigh[ nLen-1 ];
				IsBigMark = false;
			}
			continue;
		}
		else
		{
			IsBigMark = true;
			if( nZeroNum>0 )    // ,
			{
				nZeroNum = 0;
				str << g_oLangRec.GetString(421);
			}
			str << szChinese[ nChar - '0' ];
			if( nLen > 0 )
			{
				if( nLen < 9 )
				{
					nHigh = nLen-1;
				}
				else
				{
					nLen = nLen % 9;
					nHigh = nLen;
				}
				str << szHigh[nHigh];

				// 
				if( nHigh==3 || nHigh==7 )
				{
					IsBigMark = false;
				}
			}
		}
	}
    str << ends;

	// ,
	string rv = str.str();
	if( rv.length()>=4 && rv.substr( 0, 4 ) == g_oLangRec.GetString(437) )
		return rv.substr( 2, rv.length() );

	return rv;
}
