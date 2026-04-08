
#include "stdafx.h"
#include <time.h>

namespace {
inline std::string EscapeSqlLiteral(const char* input)
{
    if (!input) return {};
    std::string out;
    out.reserve(strlen(input) + 16);
    for (const char* p = input; *p != '\0'; ++p)
    {
        if (*p == '\'')
            out += "''";
        else
            out.push_back(*p);
    }
    return out;
}
} // namespace


// Log
class CTradeTableLog : public cfl_rs
{
public:
    CTradeTableLog(cfl_db *pDB)
        :cfl_rs(pDB, "Trade_Log", 10)
    {
    
	}

	void ExecLogSQL(const char* time, const char* gameServerName, const char* action, const char *pszChaFrom, const char *pszChaTo, const char *pszTrade)
	{
		constexpr char format[] = "insert into Trade_Log(ExecuteTime,GameServer,[Action],[From],[To],Memo) values ('%s','%s','%s','%s','%s','%s')";

        const std::string escTime = EscapeSqlLiteral(time);
        const std::string escServer = EscapeSqlLiteral(gameServerName);
        const std::string escAction = EscapeSqlLiteral(action);
        const std::string escFrom = EscapeSqlLiteral(pszChaFrom);
        const std::string escTo = EscapeSqlLiteral(pszChaTo);
        const std::string escMemo = EscapeSqlLiteral(pszTrade);

		char sql[4096];
		memset(sql, 0, sizeof(sql));
		int rc = _snprintf_s(sql, sizeof(sql), _TRUNCATE, format,
            escTime.c_str(), escServer.c_str(), escAction.c_str(), escFrom.c_str(), escTo.c_str(), escMemo.c_str());
        if (rc < 0)
        {
            ToLogService("db", LogLevel::Error, "trade log SQL truncated, skip write");
            return;
        }
		
		SQLRETURN l_sqlret  =  this->exec_sql_direct(sql);
		if(!DBOK(l_sqlret))
		{
			//LG("gamelog", "log, sql = [%s]!\n", sql);
			ToLogService("db", LogLevel::Error, "add log note failed, sql = [{}]!", sql);
		}
	}
};

class CTradeLogDB
{
public:

    CTradeLogDB()
    : _connect(), _tab_log(NULL), m_bInitOK(FALSE)
    {

    }

    BOOL    Init();

	void ExecLogSQL(const char* gameServerName, const char* action, const char *pszChaFrom, const char *pszChaTo, const char *pszTrade)
	{
		if (!_tab_log)
			return;

		time_t ltime;
		time(&ltime);

		tm ttm{};
        if (localtime_s(&ttm, &ltime) != 0)
        {
            ToLogService("db", LogLevel::Error, "trade log time conversion failed");
            return;
        }
		char buff[20];
        int rc = _snprintf_s(buff, sizeof(buff), _TRUNCATE, "%04i/%02i/%02i %02i:%02i:%02i",
            ttm.tm_year + 1900, ttm.tm_mon + 1, ttm.tm_mday, ttm.tm_hour, ttm.tm_min, ttm.tm_sec);
        if (rc < 0)
            return;
		
		//2008/03/21 12:00:00
		_tab_log->ExecLogSQL(buff, gameServerName, action, pszChaFrom, pszChaTo, pszTrade);
	}
	
	BOOL	m_bInitOK;

protected:

    cfl_db			_connect;
	CTradeTableLog*		_tab_log;
};


extern CTradeLogDB tradeLog_db;
