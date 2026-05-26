#include "stdafx.h"
#include "Character.h"
#include "Player.h"
#include "GameDB.h"
#include "ChaAttrType.h"
#include "SubMap.h"
#include "Config.h"
#include "Guild.h"
#include "CommFunc.h"
#include "lua_gamectrl.h"
#include <array>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cctype>
#include <cstdlib>
#include <memory>
#include <set>
#include <utility>
#include <bcrypt.h>

// AUD-FIX: Ensure standard ODBC and crypto libraries are linked.
// Failure to link these often prevents the DBC library project from building its output .lib.
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "odbc32.lib")
#pragma comment(lib, "odbccp32.lib")

using namespace std;

static ULONGLONG GetSteadyTickMs()
{
	return static_cast<ULONGLONG>(std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::steady_clock::now().time_since_epoch()).count());
}

static bool SecureRandomIntInclusive(int minValue, int maxValue, int& result)
{
	if (minValue > maxValue)
	{
		return false;
	}

	const long long lower = static_cast<long long>(minValue);
	const unsigned long long range = static_cast<unsigned long long>(static_cast<long long>(maxValue) - lower) + 1ULL;
	const unsigned long long limit = ULLONG_MAX - (ULLONG_MAX % range);
	unsigned long long randomValue = 0;
	do
	{
		if (!BCRYPT_SUCCESS(BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&randomValue),
			sizeof(randomValue), BCRYPT_USE_SYSTEM_PREFERRED_RNG)))
		{
			return false;
		}
	} while (limit != 0 && randomValue >= limit);

	result = static_cast<int>(lower + static_cast<long long>(randomValue % range));
	return true;
}

class ScopedSqlStatement
{
public:
	explicit ScopedSqlStatement(SQLHDBC hdbc)
		: _hstmt(SQL_NULL_HSTMT), _allocResult(SQLAllocHandle(SQL_HANDLE_STMT, hdbc, &_hstmt))
	{
	}

	~ScopedSqlStatement()
	{
		if (_hstmt != SQL_NULL_HSTMT)
		{
			SQLFreeStmt(_hstmt, SQL_CLOSE);
			SQLFreeStmt(_hstmt, SQL_RESET_PARAMS);
			SQLFreeStmt(_hstmt, SQL_UNBIND);
			SQLFreeHandle(SQL_HANDLE_STMT, _hstmt);
		}
	}

	ScopedSqlStatement(const ScopedSqlStatement&) = delete;
	ScopedSqlStatement& operator=(const ScopedSqlStatement&) = delete;

	SQLHSTMT get() const
	{
		return _hstmt;
	}

	SQLRETURN AllocResult() const
	{
		return _allocResult;
	}

	SQLRETURN SetQueryTimeout(SQLULEN seconds = 50) const
	{
		if (_hstmt == SQL_NULL_HSTMT)
		{
			return _allocResult;
		}
		return SQLSetStmtAttr(_hstmt, SQL_ATTR_QUERY_TIMEOUT, reinterpret_cast<SQLPOINTER>(seconds), 0);
	}

private:
	SQLHSTMT _hstmt;
	SQLRETURN _allocResult;
};

template<size_t Size>
struct SqlTextColumn
{
	std::array<char, Size> value{};
	SQLLEN length = 0;

	char* data()
	{
		return value.data();
	}

	SQLLEN capacity() const
	{
		return static_cast<SQLLEN>(value.size());
	}

	const char* c_str() const
	{
		return length == SQL_NULL_DATA ? "" : value.data();
	}

	std::string str() const
	{
		return length == SQL_NULL_DATA ? std::string() : std::string(value.data());
	}
};

struct SqlIntColumn
{
	SQLINTEGER value = 0;
	SQLLEN length = 0;

	bool isNull() const
	{
		return length == SQL_NULL_DATA;
	}
};

struct SqlBigIntColumn
{
	SQLBIGINT value = 0;
	SQLLEN length = 0;

	bool isNull() const
	{
		return length == SQL_NULL_DATA;
	}
};

struct SChunkedTextParam
{
	const std::string* value = nullptr;
	SQLLEN indicator = 0;
};

class OdbcParamBinder
{
public:
	explicit OdbcParamBinder(SQLHSTMT hstmt)
		: _hstmt(hstmt)
	{
		_intValues.reserve(96);
		_bigIntValues.reserve(32);
		_indicators.reserve(160);
		_chunkedText.reserve(32);
	}

	bool BindInt(SQLINTEGER value, const char* context)
	{
		_intValues.push_back(value);
		_indicators.push_back(0);
		return BindValue(SQL_C_SLONG, SQL_INTEGER, &_intValues.back(), 0, 0, &_indicators.back(), context);
	}

	bool BindBigInt(SQLBIGINT value, const char* context)
	{
		_bigIntValues.push_back(value);
		_indicators.push_back(0);
		return BindValue(SQL_C_SBIGINT, SQL_BIGINT, &_bigIntValues.back(), 0, 0, &_indicators.back(), context);
	}

	bool BindText(const std::string& value, const char* context)
	{
		constexpr size_t kChunkThreshold = 4096;
		const SQLULEN columnSize = static_cast<SQLULEN>(std::max<size_t>(value.size(), 1));
		if (value.size() > kChunkThreshold)
		{
			auto param = std::make_unique<SChunkedTextParam>();
			param->value = &value;
			param->indicator = SQL_LEN_DATA_AT_EXEC(static_cast<SQLLEN>(value.size()));
			SChunkedTextParam* token = param.get();
			_chunkedText.push_back(std::move(param));
			return BindValue(SQL_C_CHAR, SQL_LONGVARCHAR, token, columnSize, 0, &token->indicator, context);
		}

		_indicators.push_back(static_cast<SQLLEN>(value.size()));
		return BindValue(SQL_C_CHAR, SQL_LONGVARCHAR, const_cast<char*>(value.c_str()), columnSize,
			static_cast<SQLLEN>(value.size() + 1), &_indicators.back(), context);
	}

	bool PutChunkedText(SQLPOINTER token, const char* context) const
	{
		auto* param = reinterpret_cast<SChunkedTextParam*>(token);
		if (!param || !param->value)
		{
			ToLogService("db", LogLevel::Error, "{} failed: SQLParamData returned invalid chunk token.", context);
			return false;
		}

		constexpr size_t kChunkSize = 4096;
		const std::string& value = *param->value;
		for (size_t offset = 0; offset < value.size(); offset += kChunkSize)
		{
			const size_t remaining = value.size() - offset;
			const size_t chunkSize = remaining < kChunkSize ? remaining : kChunkSize;
			SQLRETURN sqlret = SQLPutData(_hstmt,
				const_cast<char*>(value.data() + offset),
				static_cast<SQLLEN>(chunkSize));
			if (!SQL_SUCCEEDED(sqlret))
			{
				ToLogService("db", LogLevel::Error, "{} failed: SQLPutData rejected chunk. offset={}, chunk_size={}, sql_result={}",
					context, offset, chunkSize, static_cast<int>(sqlret));
				return false;
			}
		}
		return true;
	}

private:
	bool BindValue(SQLSMALLINT cType, SQLSMALLINT sqlType, SQLPOINTER value, SQLULEN columnSize,
		SQLLEN bufferLength, SQLLEN* indicator, const char* context)
	{
		const SQLUSMALLINT index = _nextIndex++;
		SQLRETURN sqlret = SQLBindParameter(_hstmt, index, SQL_PARAM_INPUT, cType, sqlType,
			columnSize, 0, value, bufferLength, indicator);
		if (!SQL_SUCCEEDED(sqlret))
		{
			ToLogService("db", LogLevel::Error, "{} failed: SQLBindParameter rejected parameter {}. sql_result={}",
				context, static_cast<int>(index), static_cast<int>(sqlret));
			return false;
		}
		return true;
	}

	SQLHSTMT _hstmt = SQL_NULL_HSTMT;
	SQLUSMALLINT _nextIndex = 1;
	std::vector<SQLINTEGER> _intValues;
	std::vector<SQLBIGINT> _bigIntValues;
	std::vector<SQLLEN> _indicators;
	std::vector<std::unique_ptr<SChunkedTextParam>> _chunkedText;
};

template<typename BindParameters>
static bool ExecutePreparedNonQuery(cfl_db* db, SQLHDBC hdbc, const char* sql, const char* context,
	BindParameters bindParameters, SQLLEN& affectedRows)
{
	if (!db)
	{
		return false;
	}

	std::lock_guard<std::recursive_mutex> dbLock(db->connection_mutex());
	affectedRows = 0;
	ScopedSqlStatement stmt(hdbc);
	SQLHSTMT hstmt = stmt.get();
	SQLRETURN sqlret = stmt.AllocResult();
	if (!SQL_SUCCEEDED(sqlret))
	{
		ToLogService("db", LogLevel::Error, "{} failed: SQLAllocHandle rejected. sql_result={}", context, static_cast<int>(sqlret));
		return false;
	}

	sqlret = stmt.SetQueryTimeout();
	if (!SQL_SUCCEEDED(sqlret))
	{
		ToLogService("db", LogLevel::Error, "{} failed: SQLSetStmtAttr rejected. sql_result={}", context, static_cast<int>(sqlret));
		return false;
	}

	sqlret = SQLPrepare(hstmt, reinterpret_cast<SQLCHAR*>(const_cast<char*>(sql)), SQL_NTS);
	if (!SQL_SUCCEEDED(sqlret))
	{
		ToLogService("db", LogLevel::Error, "{} failed: SQLPrepare rejected. sql_result={}", context, static_cast<int>(sqlret));
		return false;
	}

	OdbcParamBinder binder(hstmt);
	if (!bindParameters(binder))
	{
		return false;
	}

	sqlret = SQLExecute(hstmt);
	while (sqlret == SQL_NEED_DATA)
	{
		SQLPOINTER token = nullptr;
		sqlret = SQLParamData(hstmt, &token);
		if (sqlret == SQL_NEED_DATA)
		{
			if (!binder.PutChunkedText(token, context))
			{
				return false;
			}
		}
	}

	if (!SQL_SUCCEEDED(sqlret))
	{
		ToLogService("db", LogLevel::Error, "{} failed: SQLExecute rejected. sql_result={}", context, static_cast<int>(sqlret));
		return false;
	}

	sqlret = SQLRowCount(hstmt, &affectedRows);
	if (!SQL_SUCCEEDED(sqlret))
	{
		ToLogService("db", LogLevel::Error, "{} failed: SQLRowCount rejected. sql_result={}", context, static_cast<int>(sqlret));
		return false;
	}
	return true;
}

static bool ExecutePreparedTextUpdateById(cfl_db* db, SQLHDBC hdbc, const char* sql, const char* context,
	const std::string& value, SQLINTEGER id, SQLLEN& affectedRows)
{
	return ExecutePreparedNonQuery(db, hdbc, sql, context,
		[&](OdbcParamBinder& binder)
		{
			return binder.BindText(value, context) &&
				binder.BindInt(id, context);
		},
		affectedRows);
}

static bool TryExecuteInsertReturningLong(cfl_db* db, SQLHDBC hdbc, const char* sql, long& value, const char* context)
{
	if (!db)
	{
		return false;
	}
	std::lock_guard<std::recursive_mutex> dbLock(db->connection_mutex());
	value = 0;
	ScopedSqlStatement stmt(hdbc);
	SQLHSTMT hstmt = stmt.get();
	SQLRETURN sqlret = stmt.AllocResult();
	if (!SQL_SUCCEEDED(sqlret))
	{
		ToLogService("map", "{} failed: SQLAllocHandle rejected. sql_result={}", context, static_cast<int>(sqlret));
		return false;
	}

	bool ok = false;
	char idBuf[64] = {};
	SQLLEN idLen = 0;
	do
	{
		sqlret = stmt.SetQueryTimeout();
		if (!SQL_SUCCEEDED(sqlret))
		{
			ToLogService("map", "{} failed: SQLSetStmtAttr rejected. sql_result={}", context, static_cast<int>(sqlret));
			break;
		}

		sqlret = SQLPrepare(hstmt, reinterpret_cast<SQLCHAR*>(const_cast<char*>(sql)), SQL_NTS);
		if (!SQL_SUCCEEDED(sqlret))
		{
			ToLogService("map", "{} failed: SQLPrepare rejected. sql_result={}", context, static_cast<int>(sqlret));
			break;
		}

		sqlret = SQLExecute(hstmt);
		if (!SQL_SUCCEEDED(sqlret))
		{
			ToLogService("map", "{} failed: SQLExecute rejected. sql_result={}", context, static_cast<int>(sqlret));
			break;
		}

		sqlret = SQLFetch(hstmt);
		if (!SQL_SUCCEEDED(sqlret))
		{
			ToLogService("map", "{} failed: SQLFetch returned no identity row. sql_result={}", context, static_cast<int>(sqlret));
			break;
		}

		sqlret = SQLGetData(hstmt, 1, SQL_C_CHAR, idBuf, sizeof(idBuf), &idLen);
		if (!SQL_SUCCEEDED(sqlret))
		{
			ToLogService("map", "{} failed: SQLGetData rejected. sql_result={}", context, static_cast<int>(sqlret));
			break;
		}

		char* endPtr = nullptr;
		errno = 0;
		const long parsed = std::strtol(idBuf, &endPtr, 10);
		if (idBuf == endPtr || errno == ERANGE || parsed <= 0)
		{
			ToLogService("map", "{} failed: returned identity conversion rejected. raw_value={}", context, idBuf);
			break;
		}
		while (*endPtr && std::isspace(static_cast<unsigned char>(*endPtr)))
		{
			++endPtr;
		}
		if (*endPtr != '\0')
		{
			ToLogService("map", "{} failed: returned identity has trailing data. raw_value={}", context, idBuf);
			break;
		}

		value = parsed;
		ok = true;
	} while (0);

	return ok;
}

class ScopedDbTransaction
{
public:
	explicit ScopedDbTransaction(cfl_rs& recordset)
		: _recordset(recordset), _active(recordset.begin_tran())
	{
	}

	~ScopedDbTransaction()
	{
		if (_active)
		{
			_recordset.rollback();
		}
	}

	bool Begun() const
	{
		return _active;
	}

	bool Commit()
	{
		if (!_active)
		{
			return false;
		}
		if (!_recordset.commit_tran())
		{
			return false;
		}
		_active = false;
		return true;
	}

	void Rollback()
	{
		if (_active)
		{
			_recordset.rollback();
			_active = false;
		}
	}

private:
	cfl_rs& _recordset;
	bool _active;
};

static bool TrySha256Digest(const char* value, unsigned char (&digest)[32])
{
	BCRYPT_ALG_HANDLE hAlg = nullptr;
	BCRYPT_HASH_HANDLE hHash = nullptr;
	DWORD cbData = 0;
	DWORD objectLength = 0;
	DWORD hashLength = 0;
	std::vector<unsigned char> hashObject;

	NTSTATUS status = BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0);
	if (!BCRYPT_SUCCESS(status))
	{
		return false;
	}

	status = BCryptGetProperty(hAlg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&objectLength),
		sizeof(objectLength), &cbData, 0);
	if (BCRYPT_SUCCESS(status))
	{
		status = BCryptGetProperty(hAlg, BCRYPT_HASH_LENGTH, reinterpret_cast<PUCHAR>(&hashLength),
			sizeof(hashLength), &cbData, 0);
	}
	if (!BCRYPT_SUCCESS(status) || hashLength != sizeof(digest))
	{
		BCryptCloseAlgorithmProvider(hAlg, 0);
		return false;
	}

	hashObject.resize(objectLength);
	status = BCryptCreateHash(hAlg, &hHash, hashObject.data(), objectLength, nullptr, 0, 0);
	if (BCRYPT_SUCCESS(status))
	{
		status = BCryptHashData(hHash, reinterpret_cast<PUCHAR>(const_cast<char*>(value ? value : "")),
			static_cast<ULONG>(strlen(value ? value : "")), 0);
	}
	if (BCRYPT_SUCCESS(status))
	{
		status = BCryptFinishHash(hHash, digest, sizeof(digest), 0);
	}

	if (hHash)
	{
		BCryptDestroyHash(hHash);
	}
	BCryptCloseAlgorithmProvider(hAlg, 0);
	return BCRYPT_SUCCESS(status);
}

static std::string HashLegacyGuildPassword(const char* passwd)
{
	unsigned char digest[32] = {};
	if (!TrySha256Digest(passwd ? passwd : "", digest))
	{
		return "";
	}

	static const char hex[] = "0123456789abcdef";
	std::string encoded = "S2:";
	encoded.reserve(19);
	for (size_t i = 0; i < 8; ++i)
	{
		encoded.push_back(hex[(digest[i] >> 4) & 0x0F]);
		encoded.push_back(hex[digest[i] & 0x0F]);
	}
	return encoded;
}

static bool TryFillRandomBytes(unsigned char* buffer, size_t length)
{
	return buffer && BCRYPT_SUCCESS(BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(buffer),
		static_cast<ULONG>(length), BCRYPT_USE_SYSTEM_PREFERRED_RNG));
}

static bool TryPbkdf2Sha256(const char* password, const unsigned char* salt, size_t saltLength,
	unsigned char* output, size_t outputLength)
{
	if (!salt || saltLength == 0 || !output || outputLength == 0)
	{
		return false;
	}

	BCRYPT_ALG_HANDLE hAlg = nullptr;
	NTSTATUS status = BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG);
	if (!BCRYPT_SUCCESS(status))
	{
		return false;
	}

	const char* safePassword = password ? password : "";
	typedef NTSTATUS (WINAPI *BCryptDeriveKeyPBKDF2Proc)(BCRYPT_ALG_HANDLE, PUCHAR, ULONG, PUCHAR, ULONG, ULONGLONG, PUCHAR, ULONG, ULONG);
	static BCryptDeriveKeyPBKDF2Proc deriveKey = []() -> BCryptDeriveKeyPBKDF2Proc
	{
		HMODULE bcryptModule = GetModuleHandleA("bcrypt.dll");
		if (!bcryptModule)
		{
			bcryptModule = LoadLibraryA("bcrypt.dll");
		}
		return bcryptModule ?
			reinterpret_cast<BCryptDeriveKeyPBKDF2Proc>(GetProcAddress(bcryptModule, "BCryptDeriveKeyPBKDF2")) : nullptr;
	}();
	if (!deriveKey)
	{
		BCryptCloseAlgorithmProvider(hAlg, 0);
		return false;
	}

	status = deriveKey(hAlg,
		reinterpret_cast<PUCHAR>(const_cast<char*>(safePassword)),
		static_cast<ULONG>(strlen(safePassword)),
		const_cast<PUCHAR>(salt),
		static_cast<ULONG>(saltLength),
		100000,
		output,
		static_cast<ULONG>(outputLength),
		0);

	BCryptCloseAlgorithmProvider(hAlg, 0);
	return BCRYPT_SUCCESS(status);
}

static std::string Base64UrlEncodeNoPad(const unsigned char* data, size_t length)
{
	static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
	std::string encoded;
	encoded.reserve(((length * 8) + 5) / 6);

	unsigned int accumulator = 0;
	int bits = 0;
	for (size_t i = 0; i < length; ++i)
	{
		accumulator = (accumulator << 8) | data[i];
		bits += 8;
		while (bits >= 6)
		{
			bits -= 6;
			encoded.push_back(alphabet[(accumulator >> bits) & 0x3F]);
		}
	}
	if (bits > 0)
	{
		encoded.push_back(alphabet[(accumulator << (6 - bits)) & 0x3F]);
	}

	return encoded;
}

static int Base64UrlDecodeValue(char value)
{
	if (value >= 'A' && value <= 'Z') return value - 'A';
	if (value >= 'a' && value <= 'z') return value - 'a' + 26;
	if (value >= '0' && value <= '9') return value - '0' + 52;
	if (value == '-') return 62;
	if (value == '_') return 63;
	return -1;
}

static bool Base64UrlDecodeNoPad(const char* text, size_t length, std::vector<unsigned char>& output)
{
	output.clear();
	unsigned int accumulator = 0;
	int bits = 0;
	for (size_t i = 0; i < length; ++i)
	{
		const int decoded = Base64UrlDecodeValue(text[i]);
		if (decoded < 0)
		{
			return false;
		}
		accumulator = (accumulator << 6) | static_cast<unsigned int>(decoded);
		bits += 6;
		if (bits >= 8)
		{
			bits -= 8;
			output.push_back(static_cast<unsigned char>((accumulator >> bits) & 0xFF));
		}
	}
	if (bits > 0 && (accumulator & ((1U << bits) - 1U)) != 0)
	{
		return false;
	}
	return true;
}

static bool ConstantTimeEquals(const unsigned char* left, const unsigned char* right, size_t length)
{
	if (!left || !right)
	{
		return false;
	}

	unsigned char diff = 0;
	for (size_t i = 0; i < length; ++i)
	{
		diff |= static_cast<unsigned char>(left[i] ^ right[i]);
	}
	return diff == 0;
}

static bool IsSensitiveConnectionStringKey(std::string key)
{
	size_t first = 0;
	while (first < key.size() && std::isspace(static_cast<unsigned char>(key[first])))
	{
		++first;
	}
	size_t last = key.size();
	while (last > first && std::isspace(static_cast<unsigned char>(key[last - 1])))
	{
		--last;
	}
	key = key.substr(first, last - first);
	for (size_t i = 0; i < key.size(); ++i)
	{
		key[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(key[i])));
	}

	return key == "pwd" ||
		key == "password" ||
		key == "uid" ||
		key == "user id" ||
		key == "user" ||
		key == "account key" ||
		key == "access key" ||
		key == "access token" ||
		key == "token" ||
		key == "secret" ||
		key == "client secret";
}

static std::string MaskConnectionStringForLog(const std::string& connectionString)
{
	std::string masked;
	size_t start = 0;
	while (start < connectionString.size())
	{
		const size_t end = connectionString.find(';', start);
		std::string token = connectionString.substr(start, end == std::string::npos ? std::string::npos : end - start);
		const size_t equals = token.find('=');
		if (equals != std::string::npos && IsSensitiveConnectionStringKey(token.substr(0, equals)))
		{
			token = token.substr(0, equals + 1) + "***";
		}
		if (!masked.empty())
		{
			masked.push_back(';');
		}
		masked += token;
		if (end == std::string::npos)
		{
			break;
		}
		start = end + 1;
	}
	return masked;
}

static std::string GetGameDbConnectionString()
{
	char envValue[2048] = {};
	const DWORD envLength = GetEnvironmentVariableA("GAMEDB_CONNECTION_STRING", envValue, sizeof(envValue));
	if (envLength > 0 && envLength < sizeof(envValue))
	{
		return envValue;
	}

	return "DRIVER={ODBC Driver 17 for SQL Server};SERVER=localhost;DATABASE=gamedb;Trusted_Connection=Yes;";
}

static std::string HashGuildPassword(const char* passwd)
{
	constexpr size_t saltLength = 5;
	constexpr size_t verifierLength = 8;
	std::array<unsigned char, saltLength> salt = {};
	std::array<unsigned char, 32> digest = {};
	std::array<unsigned char, saltLength + verifierLength> payload = {};

	if (!TryFillRandomBytes(salt.data(), salt.size()) ||
		!TryPbkdf2Sha256(passwd ? passwd : "", salt.data(), salt.size(), digest.data(), digest.size()))
	{
		return "";
	}

	memcpy(payload.data(), salt.data(), salt.size());
	memcpy(payload.data() + salt.size(), digest.data(), verifierLength);
	return std::string("P:") + Base64UrlEncodeNoPad(payload.data(), payload.size());
}

static bool VerifyGuildPassword(const char* passwd, const std::string& storedVerifier)
{
	if (storedVerifier.rfind("P:", 0) == 0)
	{
		constexpr size_t saltLength = 5;
		constexpr size_t verifierLength = 8;
		std::vector<unsigned char> payload;
		if (!Base64UrlDecodeNoPad(storedVerifier.c_str() + 2, storedVerifier.size() - 2, payload) ||
			payload.size() != saltLength + verifierLength)
		{
			return false;
		}

		std::array<unsigned char, 32> digest = {};
		if (!TryPbkdf2Sha256(passwd ? passwd : "", payload.data(), saltLength, digest.data(), digest.size()))
		{
			return false;
		}
		return ConstantTimeEquals(digest.data(), payload.data() + saltLength, verifierLength);
	}

	if (storedVerifier.rfind("S2:", 0) == 0)
	{
		return storedVerifier == HashLegacyGuildPassword(passwd);
	}

	return storedVerifier == (passwd ? passwd : "");
}

static std::string EscapeSqlLiteral(const char* value)
{
	if (!value)
	{
		return "";
	}

	std::string escaped;
	escaped.reserve(strlen(value) + 8);
	for (const char* current = value; *current != '\0'; ++current)
	{
		if (*current == '\'')
		{
			escaped += "''";
		}
		else
		{
			escaped.push_back(*current);
		}
	}

	return escaped;
}

static bool TryParseSqlIntLiteral(const char* value, int& parsedValue)
{
	if (!value)
	{
		return false;
	}

	while (*value && std::isspace(static_cast<unsigned char>(*value)))
	{
		++value;
	}

	if (*value == '\0')
	{
		return false;
	}

	errno = 0;
	char* endPtr = nullptr;
	const long parsedLong = std::strtol(value, &endPtr, 10);
	if (value == endPtr)
	{
		return false;
	}

	while (*endPtr && std::isspace(static_cast<unsigned char>(*endPtr)))
	{
		++endPtr;
	}

	if (*endPtr != '\0')
	{
		return false;
	}

	if (errno == ERANGE || parsedLong < INT_MIN || parsedLong > INT_MAX)
	{
		return false;
	}

	parsedValue = static_cast<int>(parsedLong);
	return true;
}

static bool TryParseSqlLongLongLiteral(const char* value, long long& parsedValue)
{
	if (!value)
	{
		return false;
	}

	while (*value && std::isspace(static_cast<unsigned char>(*value)))
	{
		++value;
	}

	if (*value == '\0')
	{
		return false;
	}

	errno = 0;
	char* endPtr = nullptr;
	const long long parsed = std::strtoll(value, &endPtr, 10);
	if (value == endPtr)
	{
		return false;
	}

	while (*endPtr && std::isspace(static_cast<unsigned char>(*endPtr)))
	{
		++endPtr;
	}

	if (*endPtr != '\0' || errno == ERANGE)
	{
		return false;
	}

	parsedValue = parsed;
	return true;
}

static bool TryParseSqlUnsignedLongLongLiteral(const char* value, unsigned long long& parsedValue)
{
	if (!value)
	{
		return false;
	}

	while (*value && std::isspace(static_cast<unsigned char>(*value)))
	{
		++value;
	}

	if (*value == '\0' || *value == '-')
	{
		return false;
	}

	errno = 0;
	char* endPtr = nullptr;
	const unsigned long long parsed = std::strtoull(value, &endPtr, 10);
	if (value == endPtr)
	{
		return false;
	}

	while (*endPtr && std::isspace(static_cast<unsigned char>(*endPtr)))
	{
		++endPtr;
	}

	if (*endPtr != '\0' || errno == ERANGE)
	{
		return false;
	}

	parsedValue = parsed;
	return true;
}

static bool IsTicketDigit(char value)
{
	return value >= '0' && value <= '9';
}

static bool IsTicketWildcard(char value)
{
	return value == 'X';
}

static bool IsTicketCharAllowed(char value)
{
	return IsTicketDigit(value) || IsTicketWildcard(value);
}

char	szDBLog[256] = "DBData";
//-------------------
// 
//-------------------
BOOL CTableCha::VerifyName(const char* pszName)
{
	ToLogService("map", LogLevel::Debug, "VerifyName requested. has_name={}", pszName ? 1 : 0);
	if (!pszName)
	{
		ToLogService("map", "VerifyName rejected null name.");
		return FALSE;
	}

	char sql[SQL_MAXLEN];
	if (_snprintf_s(sql, sizeof(sql), _TRUNCATE, "select atorNome from %s where atorNome = ?", _get_table()) < 0)
	{
		ToLogService("map", "VerifyName prepared SQL build overflow.");
		return FALSE;
	}

	std::lock_guard<std::recursive_mutex> dbLock(_db->connection_mutex());
	ScopedSqlStatement stmt(_hdbc);
	SQLHSTMT hstmt = stmt.get();
	SQLRETURN sqlret = stmt.AllocResult();
	if (!SQL_SUCCEEDED(sqlret))
	{
		handle_err(_hdbc, SQL_HANDLE_DBC, sqlret);
		return FALSE;
	}

	BOOL found = FALSE;
	SQLLEN nameLen = static_cast<SQLLEN>(strlen(pszName));
	do
	{
		sqlret = stmt.SetQueryTimeout();
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			break;
		}

		sqlret = SQLPrepare(hstmt, reinterpret_cast<SQLCHAR*>(sql), SQL_NTS);
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			break;
		}

		sqlret = SQLBindParameter(hstmt, 1, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_VARCHAR,
			static_cast<SQLULEN>(nameLen), 0, const_cast<char*>(pszName), static_cast<SQLLEN>(nameLen + 1), &nameLen);
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			break;
		}

		sqlret = SQLExecute(hstmt);
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			break;
		}

		sqlret = SQLFetch(hstmt);
		if (DBOK(sqlret))
		{
			found = TRUE;
		}
		else if (!DBNODATA(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
		}
	} while (0);

	if (!found)
	{
		ToLogService("map", LogLevel::Debug, "VerifyName returned no match.");
	}
	return found;
}

std::string CTableCha::GetName(int cha_id) 
{
	ToLogService("map", "GetName requested. cha_id={}", cha_id);
	string buf[1];
	const auto param = "atorNome";
	char filter[80]; 
	if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "atorID = %d", cha_id) < 0)
	{
		ToLogService("map", "GetName filter format overflow for cha_id={}", cha_id);
		return "";
	}
	bool ret = _get_row(buf, 1, param, filter);
	if (!ret)
	{
		ToLogService("map", "GetName returned empty result for cha_id={}", cha_id);
	}
	return ret ? buf[0] : "";
}

#define defKITBAG_DATA_STRING_LEN	8192
#define defSKILLBAG_DATA_STRING_LEN	1500
#define defSHORTCUT_DATA_STRING_LEN	1500
#define defSSTATE_DATE_STRING_LIN	1024

const int g_cnCol = 64;

struct SDbScratchContext
{
	string buf[g_cnCol];
	char sql[SQL_MAXLEN]{};
	char kitbag[defKITBAG_DATA_STRING_LEN]{};
	char kitbagTmp[defKITBAG_DATA_STRING_LEN]{};
	char equip[defKITBAG_DATA_STRING_LEN]{};
	char look[defLOOK_DATA_STRING_LEN]{};
	char skillbag[defSKILLBAG_DATA_STRING_LEN]{};
	char shortcut[defSHORTCUT_DATA_STRING_LEN]{};
	char extendAttr[ROLE_MAXSIZE_DBMISCOUNT]{};
	char missionInfo[ROLE_MAXSIZE_DBMISSION]{};
	char missionRecord[ROLE_MAXSIZE_DBRECORD]{};
	char missionTrigger[ROLE_MAXSIZE_DBTRIGGER]{};
	char missionCount[ROLE_MAXSIZE_DBMISCOUNT]{};

	void Reset()
	{
		for (auto& value : buf)
		{
			value.clear();
		}
		sql[0] = '\0';
		kitbag[0] = '\0';
		kitbagTmp[0] = '\0';
		equip[0] = '\0';
		look[0] = '\0';
		skillbag[0] = '\0';
		shortcut[0] = '\0';
		extendAttr[0] = '\0';
		missionInfo[0] = '\0';
		missionRecord[0] = '\0';
		missionTrigger[0] = '\0';
		missionCount[0] = '\0';
	}
};

thread_local SDbScratchContext g_defaultDbScratchContext;
thread_local SDbScratchContext* g_currentDbScratchContext = &g_defaultDbScratchContext;
thread_local std::vector<std::unique_ptr<SDbScratchContext>> g_dbScratchStack;
thread_local size_t g_dbScratchDepth = 0;

SDbScratchContext& GetDbScratchContext()
{
	if (!g_currentDbScratchContext)
	{
		g_currentDbScratchContext = &g_defaultDbScratchContext;
	}
	return *g_currentDbScratchContext;
}

class CDbScratchScope
{
public:
	CDbScratchScope()
		: _previous(g_currentDbScratchContext)
	{
		const size_t slot = g_dbScratchDepth++;
		if (g_dbScratchStack.size() <= slot)
		{
			g_dbScratchStack.emplace_back(std::make_unique<SDbScratchContext>());
		}
		g_dbScratchStack[slot]->Reset();
		g_currentDbScratchContext = g_dbScratchStack[slot].get();
	}

	~CDbScratchScope()
	{
		if (g_dbScratchDepth > 0)
		{
			--g_dbScratchDepth;
		}
		g_currentDbScratchContext = _previous ? _previous : &g_defaultDbScratchContext;
	}

	CDbScratchScope(const CDbScratchScope&) = delete;
	CDbScratchScope& operator=(const CDbScratchScope&) = delete;

private:
	SDbScratchContext* _previous;
};

#define g_buf (GetDbScratchContext().buf)
#define g_sql (GetDbScratchContext().sql)
#define g_kitbag (GetDbScratchContext().kitbag)
#define g_kitbagTmp (GetDbScratchContext().kitbagTmp)
#define g_equip (GetDbScratchContext().equip)
#define g_look (GetDbScratchContext().look)
#define g_skillbag (GetDbScratchContext().skillbag)
#define g_shortcut (GetDbScratchContext().shortcut)
#define g_extendAttr (GetDbScratchContext().extendAttr)
#define g_szMisInfo (GetDbScratchContext().missionInfo)
#define g_szRecord (GetDbScratchContext().missionRecord)
#define g_szTrigger (GetDbScratchContext().missionTrigger)
#define g_szMisCount (GetDbScratchContext().missionCount)

bool CTableMaster::Init(void)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTableMaster::Init requested. table={}", _get_table());
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE, "select \
				   cha_id1, cha_id2, finish, relation\
				   from %s \
				   where 1=2", \
				   _get_table()) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "CTableMaster::Init SQL format overflow for table={}", _get_table());
		ToLogService("map", "SQL sentence length slop over");
		return false;
	}

	if (strlen(g_sql) >= SQL_MAXLEN)
	{
		//FILE	*pf = fopen("log\\SQL.txt", "a+");
		FILE	*pf = fopen("log\\SQLsentence_length_slopover.txt", "a+");
		if (pf)
		{
			fprintf(pf, "%s\n\n", g_sql);
			fclose(pf);
		}
		//LG("enter_map", "SQL!\n");
		ToLogService("map", "CTableMaster::Init SQL length overflow for table={}", _get_table());
		ToLogService("map", "SQL sentence length slop over");
		return false;
	}
	short sExec =  exec_sql_direct(g_sql);
	if (!DBOK(sExec))
	{
		//MessageBox(0, "(master)", "", MB_OK);
		char buffer[255];
		if (_snprintf_s(buffer, sizeof(buffer), _TRUNCATE, RES_STRING(GM_GAMEDB_CPP_00001), "master") < 0)
		{
			buffer[0] = '\0';
		}
		ToLogService("map", "CTableMaster::Init exec_sql_direct failed for table={} result={}", _get_table(), sExec);
		MessageBox(0,buffer, RES_STRING(GM_GAMEDB_CPP_00002), MB_OK);
		return false;
	}

	return true;
}

unsigned long CTableMaster::GetMasterDBID(CPlayer *pPlayer)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "GetMasterDBID requested. has_player={}", pPlayer ? 1 : 0);
	if(!pPlayer)
	{
		ToLogService("map", "GetMasterDBID skipped because player context is null");
		return 0;
	}
	CCharacter *pCha = pPlayer->GetMainCha();
	
	if (!pCha)
	{
		ToLogService("map", "GetMasterDBID skipped because main character is null for db_cha_id={}", pPlayer->GetDBChaId());
		return 0;
	}

	int nIndex = 0;
	char param[] = "cha_id2";
	char filter[80];
	if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "cha_id1=%u", pPlayer->GetDBChaId()) < 0)
	{
		ToLogService("map", "GetMasterDBID filter format overflow for db_cha_id={}", pPlayer->GetDBChaId());
		return 0;
	}
	int r = _get_row(g_buf, g_cnCol, param, filter);
	int	r1 = get_affected_rows();
	if (DBOK(r) && r1 == 1)
	{
		return (unsigned long)(Str2Int(g_buf[nIndex++]));
	}
	else
	{
		ToLogService("map", "GetMasterDBID returned no relation for db_cha_id={} db_result={} affected_rows={}", pPlayer->GetDBChaId(), r, r1);
		return (unsigned long)0;
	}
}

bool CTableMaster::IsMasterRelation(int masterID, int prenticeID)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "IsMasterRelation requested. master_id={}, prentice_id={}", masterID, prenticeID);
	char param[] = "count(*)";
	char filter[80]; 
	if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "(cha_id1=%d) and (cha_id2=%d)", prenticeID, masterID) < 0)
	{
		ToLogService("map", "IsMasterRelation filter format overflow for master_id={} prentice_id={}", masterID, prenticeID);
		return false;
	}
	int r = _get_row(g_buf, g_cnCol, param, filter);
	int	r1 = get_affected_rows();
	if (DBOK(r) && r1 == 1)
	{
		if(Str2Int(g_buf[0]) > 0)
			return true;
	}
	
	ToLogService("map", "IsMasterRelation returned false for master_id={} prentice_id={} db_result={} affected_rows={}", masterID, prenticeID, r, r1);
	return false;
}

bool CTableCha::Init(void)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTableCha::Init requested. table={}", _get_table());
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE, "select \
				atorID, atorNome, motto, icon, version, pk_ctrl, endeMem, ato_id, guild_id, guild_stat, guild_permission, job, degree, exp, \
				hp, sp, ap, tp, bomd, str, dex, agi, con, sta, luk, sail_lv, sail_exp, sail_left_exp, live_lv, live_exp, map, main_map, map_x, map_y, radius, \
				angle, olhe, skillbag, shortcut, mission, misrecord, mistrigger, miscount, birth, login_cha, live_tp, bank, \
				delflag, operdate, skill_state, kitbag, kitbag_tmp, kb_locked, credit, store_item \
				from %s \
				where 1=2", \
				_get_table()) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "CTableCha::Init SQL format overflow for table={}", _get_table());
		ToLogService("map", "SQL sentence length slop over");
		return false;
	}
	if (strlen(g_sql) >= SQL_MAXLEN)
	{
		//FILE	*pf = fopen("log\\SQL.txt", "a+");
		FILE	*pf = fopen("log\\SQLsentence_length_slopover.txt", "a+");
		if (pf)
		{
			fprintf(pf, "%s\n\n", g_sql);
			fclose(pf);
		}
		//LG("enter_map", "SQL!\n");
		ToLogService("map", "CTableCha::Init SQL length overflow for table={}", _get_table());
		ToLogService("map", "SQL sentence length slop over");
		return false;
	}
	short sExec =  exec_sql_direct(g_sql);
	if (!DBOK(sExec))
	{
		//MessageBox(0, "(character)", "", MB_OK);
		char buffer[255];
		if (_snprintf_s(buffer, sizeof(buffer), _TRUNCATE, RES_STRING(GM_GAMEDB_CPP_00001), "character") < 0)
		{
			buffer[0] = '\0';
		}
		ToLogService("map", "CTableCha::Init exec_sql_direct failed for table={} result={}", _get_table(), sExec);
		MessageBox(0,buffer, RES_STRING(GM_GAMEDB_CPP_00002), MB_OK);
		return false;
	}

	return true;
}

bool CTableCha::ShowExpRank(CCharacter* pCha, int count)
{
	ToLogService("store", "ShowExpRank requested. cha_id={}, count={}", pCha ? pCha->GetID() : 0, count);
	if (!pCha)
	{
		ToLogService("store", "ShowExpRank rejected: null character.");
		return false;
	}
	if (count < 1 || count > 100)
	{
		ToLogService("store", "ShowExpRank rejected: count out of supported range. count={}", count);
		return false;
	}
	bool ret = false;


	const char *sql_syntax = "select top %d atorNome,job,degree from %s where delflag =0 ORDER BY CASE WHEN (exp < 0) THEN (exp+4294967296) ELSE exp END DESC";
	char sql[SQL_MAXLEN];
	if (_snprintf_s(sql, sizeof(sql), _TRUNCATE, sql_syntax, count, _get_table()) < 0)
	{
		ToLogService("store", "ShowExpRank SQL format overflow for count={} table={}", count, _get_table());
		ToLogService("store", "ShowExpRank SQL sentence length slop over");
		return false;
	}

	SQLRETURN sqlret = SQL_SUCCESS;
	std::lock_guard<std::recursive_mutex> dbLock(_db->connection_mutex());
	ScopedSqlStatement stmt(_hdbc);
	SQLHSTMT hstmt = stmt.get();

	try
	{
		sqlret = stmt.AllocResult();
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(_hdbc, SQL_HANDLE_DBC, sqlret);
			ToLogService("store", "ShowExpRank failed: SQLAllocHandle rejected. character_name={}, count={}, sql_result={}",
				pCha->GetLogName(), count, static_cast<int>(sqlret));

			throw 1;
		}

		sqlret = stmt.SetQueryTimeout();
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			ToLogService("store", "ShowExpRank failed: SQLSetStmtAttr rejected. character_name={}, count={}, sql_result={}",
				pCha->GetLogName(), count, static_cast<int>(sqlret));
			throw 2;
		}

		sqlret = SQLPrepare(hstmt, reinterpret_cast<SQLCHAR*>(sql), SQL_NTS);
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			ToLogService("store", "ShowExpRank SQLPrepare returned non-success. character_name={}, count={}, sql_result={}",
				pCha->GetLogName(), count, static_cast<int>(sqlret));
			throw 3;
		}

		sqlret = SQLExecute(hstmt);
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			ToLogService("store", "ShowExpRank SQLExecute returned non-success. character_name={}, count={}, sql_result={}",
				pCha->GetLogName(), count, static_cast<int>(sqlret));
			throw 4;
		}

		SqlTextColumn<MAX_DATALEN> nameCol;
		SqlTextColumn<MAX_DATALEN> jobCol;
		SqlIntColumn degreeCol;
		sqlret = SQLBindCol(hstmt, 1, SQL_C_CHAR, nameCol.data(), nameCol.capacity(), &nameCol.length);
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			throw 5;
		}
		sqlret = SQLBindCol(hstmt, 2, SQL_C_CHAR, jobCol.data(), jobCol.capacity(), &jobCol.length);
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			throw 6;
		}
		sqlret = SQLBindCol(hstmt, 3, SQL_C_SLONG, &degreeCol.value, sizeof(degreeCol.value), &degreeCol.length);
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			throw 7;
		}

		//      count-first
		struct RankRow { std::string name; std::string job; short level; };
		std::vector<RankRow> rows;

		for (;;)
		{
			sqlret = SQLFetch(hstmt);
			if (DBNODATA(sqlret))
			{
				break;
			}
			if (!DBOK(sqlret))
			{
				handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
				throw 8;
			}
			if (sqlret != SQL_SUCCESS)
			{
				handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			}

			const int degree = degreeCol.isNull() ? 0 : static_cast<int>(degreeCol.value);
			rows.push_back({nameCol.str(), jobCol.str(), static_cast<short>(degree)});
		}

		//  :  
		{
			net::msg::McShowRankingMessage msg;
			msg.entries.reserve(rows.size());
			for (size_t i = 0; i < rows.size(); ++i)
				msg.entries.push_back({rows[i].name, rows[i].job, static_cast<int64_t>(rows[i].level), 0, 0});
			auto l_wpk = net::msg::serialize(msg);
			pCha->ReflectINFof(pCha, l_wpk);
		}
		ToLogService("store", "ShowExpRank delivered {} rows for count={} table={}", rows.size(), count, _get_table());

		ret = true;
	}
	catch (int&e)
	{
		ToLogService("common", "ShowExpRank ODBC exception position={} count={} table={}", e, count, _get_table());
	}
	catch (...)
	{
		ToLogService("common", "ShowExpRank unknown exception for count={} table={}", count, _get_table());
	}

	return ret;
}

//-----------------------
//  
//-----------------------
bool CTableCha::ReadAllData(CPlayer *pPlayer, DWORD atorID)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", LogLevel::Debug, "ReadAllData requested. has_player={}, ator_id={}", pPlayer ? 1 : 0, atorID);
	if(!pPlayer)
	{
		//LG("enter_map", "Player.\n");
		ToLogService("map", "ReadAllData failed because player context is empty for ator_id={}", atorID);
		return false;
	}
	CCharacter *pCha = pPlayer->GetMainCha();
	if (!pCha || (pPlayer->GetDBChaId() != atorID))
	{
		//LG("enter_map", ".\n");
		ToLogService("map", "ReadAllData failed because main character is missing or mismatched for ator_id={} db_cha_id={}", atorID, pPlayer->GetDBChaId());
		return false;
	}

	int nIndex = 0;
	char param[] = "ato_id, guild_stat, guild_id, hp, sp, exp, radius, angle, atorNome, motto, icon, version, pk_ctrl, degree, job, bomd, ap, tp, str, dex, agi, con, sta, luk, sail_lv, sail_exp, sail_left_exp, live_lv, live_exp, live_tp, main_map, map_x, map_y, birth, olhe, skillbag, shortcut, mission, misrecord, mistrigger, miscount, login_cha, kitbag, kitbag_tmp, map_mask, skill_state, bank, kb_locked, credit, store_item, extend, guild_permission, chatColour, IMP";
	char filter[80];
	if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "atorID=%d", atorID) < 0)
	{
		ToLogService("map", "ReadAllData filter format overflow for ator_id={}", atorID);
		return false;
	}
	int r = _get_row(g_buf, g_cnCol, param, filter);
	int	r1 = get_affected_rows();
	//LG("enter_map", "_get_row.\n");
	ToLogService("map", "ReadAllData _get_row result={} affected_rows={} ator_id={}", r, r1, atorID);
	if (DBOK(r) && r1 == 1)
	{
		auto readIntField = [&](const char* fieldName, int& value) -> bool
		{
			const std::string rawValue = g_buf[nIndex++];
			if (!TryParseSqlIntLiteral(rawValue.c_str(), value))
			{
				ToLogService("errors", LogLevel::Error, "ReadAllData invalid integer literal. ator_id={} field={} raw_value={}",
					atorID, fieldName, rawValue);
				return false;
			}
			return true;
		};
		int parsedInt = 0;
		if (!readIntField("ato_id", parsedInt)) return false;
		pPlayer->SetDBActId(parsedInt);
		if (!readIntField("guild_stat", parsedInt)) return false;
		pCha->SetGuildState(parsedInt);
		if (!readIntField("guild_id", parsedInt)) return false;
		pCha->SetGuildID(parsedInt);
		//pCha->setAttr(ATTR_GUILD_STATE, Str2Int(g_buf[nIndex++]), 1);
		//pCha->setAttr(ATTR_GUILD, Str2Int(g_buf[nIndex++]), 1);
		//pCha->setAttr(ATTR_GUILD_TYPE, game_db.GetGuildTypeByID(pCha, pCha->getAttr(ATTR_GUILD)), 1);

		if (!readIntField("hp", parsedInt)) return false;
		pCha->setAttr(ATTR_HP, parsedInt, 1);
		if (!readIntField("sp", parsedInt)) return false;
		pCha->setAttr(ATTR_SP, parsedInt, 1);
		//pCha->setAttr(ATTR_CEXP, Str2Int(g_buf[nIndex++]), 1);
		long long cexp = 0;
		if (!TryParseSqlLongLongLiteral(g_buf[nIndex++].c_str(), cexp))
		{
			ToLogService("errors", LogLevel::Error, "ReadAllData invalid cexp literal. ator_id={}", atorID);
			return false;
		}
		pCha->setAttr(ATTR_CEXP, cexp, 1);

		if (!readIntField("radius", parsedInt)) return false;
		pCha->SetRadius(parsedInt);
		if (!readIntField("angle", parsedInt)) return false;
		pCha->SetAngle(parsedInt);
		pCha->SetName((char *)g_buf[nIndex++].c_str());
		Char szLogName[defLOG_NAME_LEN] = "";
		if (_snprintf_s(szLogName, sizeof(szLogName), _TRUNCATE, "Cha-%s+%u", pCha->GetName(), pCha->GetID()) < 0)
		{
			strncpy_s(szLogName, sizeof(szLogName), "Cha-unknown", _TRUNCATE);
			ToLogService("map", "ReadAllData log name format overflow for ator_id={} cha_name={} cha_id={}", atorID, pCha->GetName(), pCha->GetID());
		}
		pCha->SetLogName(szLogName);

		pCha->SetMotto(g_buf[nIndex++].c_str());
		if (!readIntField("icon", parsedInt)) return false;
		pCha->SetIcon(parsedInt);

		if (!readIntField("version", parsedInt)) return false;
		long lVer = parsedInt;
		if (pCha->getAttr(ATTR_HP) < 0) // 
			lVer = defCHA_TABLE_NEW_VER;
		if (!readIntField("pk_ctrl", parsedInt)) return false;
		pCha->SetPKCtrl(parsedInt);

		strncpy_s(pCha->m_CChaAttr.m_szName, sizeof(pCha->m_CChaAttr.m_szName), pCha->GetName(), _TRUNCATE);
		
		if (!readIntField("degree", parsedInt)) return false;
		pCha->setAttr(ATTR_LV, parsedInt, 1);
		pCha->setAttr(ATTR_JOB, g_GetJobID(g_buf[nIndex++].c_str()), 1);
		if (!readIntField("bomd", parsedInt)) return false;
		pCha->setAttr(ATTR_GD, parsedInt, 1);
		if (!readIntField("ap", parsedInt)) return false;
		pCha->setAttr(ATTR_AP, parsedInt, 1);
		if (!readIntField("tp", parsedInt)) return false;
		pCha->setAttr(ATTR_TP, parsedInt, 1);
		if (!readIntField("str", parsedInt)) return false;
		pCha->setAttr(ATTR_BSTR, parsedInt, 1);
		if (!readIntField("dex", parsedInt)) return false;
		pCha->setAttr(ATTR_BDEX, parsedInt, 1);
		if (!readIntField("agi", parsedInt)) return false;
		pCha->setAttr(ATTR_BAGI, parsedInt, 1);
		if (!readIntField("con", parsedInt)) return false;
		pCha->setAttr(ATTR_BCON, parsedInt, 1);
		if (!readIntField("sta", parsedInt)) return false;
		pCha->setAttr(ATTR_BSTA, parsedInt, 1);
		if (!readIntField("luk", parsedInt)) return false;
		pCha->setAttr(ATTR_BLUK, parsedInt, 1);

		if (!readIntField("sail_lv", parsedInt)) return false;
		pCha->setAttr(ATTR_SAILLV, parsedInt, 1);
		//pCha->setAttr(ATTR_CSAILEXP, Str2Int(g_buf[nIndex++]), 1);
		long long sailExp = 0;
		if (!TryParseSqlLongLongLiteral(g_buf[nIndex++].c_str(), sailExp))
		{
			ToLogService("errors", LogLevel::Error, "ReadAllData invalid csailexp literal. ator_id={} log_name={}",
				atorID, pCha->GetLogName());
			return false;
		}
		pCha->setAttr(ATTR_CSAILEXP, sailExp, 1);
		long long sailLeftExp = 0;
		if (!TryParseSqlLongLongLiteral(g_buf[nIndex++].c_str(), sailLeftExp))
		{
			ToLogService("errors", LogLevel::Error, "ReadAllData invalid sail_left_exp literal. ator_id={} log_name={}",
				atorID, pCha->GetLogName());
			return false;
		}
		pCha->setAttr(ATTR_CLEFT_SAILEXP, sailLeftExp, 1);
		if (!readIntField("live_lv", parsedInt)) return false;
		pCha->setAttr(ATTR_LIFELV, parsedInt, 1);
		//pCha->setAttr(ATTR_CLIFEEXP, Str2Int(g_buf[nIndex++]), 1);
		long long lifeExp = 0;
		if (!TryParseSqlLongLongLiteral(g_buf[nIndex++].c_str(), lifeExp))
		{
			ToLogService("errors", LogLevel::Error, "ReadAllData invalid clifeexp literal. ator_id={} log_name={}",
				atorID, pCha->GetLogName());
			return false;
		}
		pCha->setAttr(ATTR_CLIFEEXP, lifeExp, 1);
		if (!readIntField("live_tp", parsedInt)) return false;
		pCha->setAttr(ATTR_LIFETP, parsedInt, 1);

		pCha->SetBirthMap(g_buf[nIndex++].c_str());
		if (!readIntField("map_x", parsedInt)) return false;
		long lPosX = parsedInt;
		if (!readIntField("map_y", parsedInt)) return false;
		long lPosY = parsedInt;
		pCha->SetPos(lPosX, lPosY);
		pCha->SetBirthCity(g_buf[nIndex++].c_str());
		//LG("enter_map", ".\n");

		int nLookDataID = -1;
		try
		{
			nLookDataID = nIndex;
			if (!pCha->String2LookDate(g_buf[nIndex++]))
			{
				//LG("enter_map", ".\n");
				ToLogService("map", "Appearance data check sum error.");
				//LG("", "dbid %uname %sresid %u.\n", atorID, pCha->GetLogName(), pCha->GetKitbagRecDBID());
				ToLogService("errors", LogLevel::Error, "the character (dbid {}name {}resid {})'s change appearance data check sum error.", atorID, pCha->GetLogName(), pCha->GetKitbagRecDBID());
				ToLogService("map", "ReadAllData appearance checksum failure ator_id={} look_data_id={} raw={}", atorID, nLookDataID, g_buf[nLookDataID].c_str());
				return false;
			}
			pCha->SetCat(pCha->m_SChaPart.sTypeID);
			//LG("enter_map", ".\n");
		}
		catch (...)
		{
			//LG("enter_map", "Strin2LookData!!!!!!!!!!!!!!!!!!!!!!!!!!!!!\n");
			ToLogService("map", "Strin2LookData error!!");
			//LG("enter_map", " %s\n", g_buf[nIndex - 1]);
			ToLogService("map", "Appearance String {}", g_buf[nIndex - 1].c_str());
			if (nLookDataID >= 0)
			{
				ToLogService("errors", LogLevel::Error, "ReadAllData appearance exception ator_id={} log_name={} look_data_id={} raw={}", atorID, pCha->GetLogName(), nLookDataID, g_buf[nLookDataID].c_str());
			}
			throw;
		}

		int	nSkillBagDataID = nIndex;
		String2SkillBagData(&pCha->m_CSkillBag, g_buf[nIndex++]);
		//LG("enter_map", ".\n");

		int	nSortcutDataID = nIndex;
		String2ShortcutData(&pCha->m_CShortcut, g_buf[nIndex++]);
		//LG("enter_map", ".\n");

		// 
		pPlayer->MisClear();
		memset( g_szMisInfo, 0, ROLE_MAXSIZE_DBMISSION );
		strncpy_s( g_szMisInfo, sizeof(g_szMisInfo), g_buf[nIndex++].c_str(), _TRUNCATE );
		if( !pPlayer->MisInit( g_szMisInfo ) )
		{
			//pCha->SystemNotice( "!" );
			pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00009) );
			ToLogService("map", "ReadAllData mission init failed for ator_id={} log_name={}", atorID, pCha->GetLogName());
		}
		//LG("enter_map", "1.\n");

		memset( g_szRecord, 0, ROLE_MAXSIZE_DBRECORD );
		strncpy_s( g_szRecord, sizeof(g_szRecord), g_buf[nIndex++].c_str(), _TRUNCATE );
		if( !pPlayer->MisInitRecord( g_szRecord ) )
		{
			//pCha->SystemNotice( "!" );
			pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00010) );
			ToLogService("map", "ReadAllData mission record init failed for ator_id={} log_name={}", atorID, pCha->GetLogName());
		}
		//LG("enter_map", "2.\n");

		memset( g_szTrigger, 0, ROLE_MAXSIZE_DBTRIGGER );
		strncpy_s( g_szTrigger, sizeof(g_szTrigger), g_buf[nIndex++].c_str(), _TRUNCATE );
		if( !pPlayer->MisInitTrigger( g_szTrigger ) )
		{
			//pCha->SystemNotice( "!" );
			pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00011) );
			ToLogService("map", "ReadAllData mission trigger init failed for ator_id={} log_name={}", atorID, pCha->GetLogName());
		}
		//LG("enter_map", "3.\n");

		memset( g_szMisCount, 0, ROLE_MAXSIZE_DBMISCOUNT );
		strncpy_s( g_szMisCount, sizeof(g_szMisCount), g_buf[nIndex++].c_str(), _TRUNCATE );
		if( !pPlayer->MisInitMissionCount( g_szMisCount ) )
		{
			//pCha->SystemNotice( "!" );
			pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00012) );
			ToLogService("map", "ReadAllData mission count init failed for ator_id={} log_name={}", atorID, pCha->GetLogName());
		}
		//LG("enter_map", "4.\n");

		string strList[2];
		Util_ResolveTextLine(g_buf[nIndex++].c_str(), strList, 2, ',');
		int loginChaType = 0;
		int loginChaId = 0;
		if (!TryParseSqlIntLiteral(strList[0].c_str(), loginChaType) || !TryParseSqlIntLiteral(strList[1].c_str(), loginChaId))
		{
			ToLogService("errors", LogLevel::Error, "ReadAllData invalid login_cha literal. ator_id={} log_name={} raw_value={},{}",
				atorID, pCha->GetLogName(), strList[0], strList[1]);
			return false;
		}
		pPlayer->SetLoginCha(loginChaType, loginChaId);
		ToLogService("map", "ReadAllData login cha parsed type={} id={} ator_id={}", loginChaType, loginChaId, atorID);

		//if (lVer != defCHA_TABLE_NEW_VER) // 
		//	SaveTableVer(atorID);

		if (!readIntField("kitbag", parsedInt) || parsedInt < 0) return false;
		pCha->SetKitbagRecDBID(parsedInt);
        
        if (!readIntField("kitbag_tmp", parsedInt) || parsedInt < 0) return false;
        pCha->SetKitbagTmpRecDBID(parsedInt);//ID
        
		if (!readIntField("map_mask", parsedInt) || parsedInt < 0) return false;
		pPlayer->SetMapMaskDBID(parsedInt);
		SetChaStateScratch(EChaStateScratchSlot::Main, g_buf[nIndex++]);
		pPlayer->Strin2BankDBIDData(g_buf[nIndex++]);

        //
        if (!readIntField("kb_locked", parsedInt)) return false;
        int iLocked = parsedInt;
        pCha->m_CKitbag.SetPwdLockState(iLocked);
        
		//
		if (!readIntField("credit", parsedInt)) return false;
		int nCredit = parsedInt;
		pCha->SetCredit(nCredit);

		if (!readIntField("store_item", parsedInt)) return false;
		pCha->SetStoreItemID(parsedInt);

		// Add by lark.li 20080723 begin
		Strin2ChaExtendAttr(pCha, g_buf[nIndex++]);
		
		
		const char* guildPermissionRaw = g_buf[nIndex++].c_str();
		long long guildPermissionDb = 0;
		unsigned long guildPermission = 0;
		if (!TryParseSqlLongLongLiteral(guildPermissionRaw, guildPermissionDb) ||
			(guildPermissionDb < 0 && guildPermissionDb != -1) ||
			(guildPermissionDb > static_cast<long long>(ULONG_MAX)))
		{
			ToLogService("errors", LogLevel::Error, "ReadAllData invalid guild_permission literal. ator_id={} log_name={} raw_value={}",
				atorID, pCha->GetLogName(), guildPermissionRaw);
			return false;
		}
		if (guildPermissionDb == -1)
		{
			guildPermission = emGldPermMax;
		}
		else
		{
			guildPermission = static_cast<unsigned long>(guildPermissionDb);
		}
		pCha->guildPermission = guildPermission;// Str2Int(g_buf[nIndex++]);
		if (!readIntField("chatColour", parsedInt)) return false;
		pCha->chatColour = parsedInt;
		if (!readIntField("IMP", parsedInt)) return false;
		pCha->SetIMP(parsedInt);
		// End

		//LG("enter_map", ".\n");
		ToLogService("map", LogLevel::Debug, "ReadAllData completed successfully for ator_id={} log_name={}", atorID, pCha->GetLogName());	
}
	else
	{
		//LG("enter_map", "_get_row()%d.%u\n", r);
		ToLogService("map", "ReadAllData failed because _get_row returned result={} affected_rows={} ator_id={}", r, r1, atorID);
		return false;
	}

	return true;
}

//-----------------
// 
//-----------------
bool CTableCha::SaveAllData(CPlayer *pPlayer, char chSaveType)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", LogLevel::Debug, "SaveAllData requested. has_player={}, save_type={}", pPlayer ? 1 : 0, static_cast<int>(chSaveType));
	if(!pPlayer)
	{
		ToLogService("db", LogLevel::Error, "SaveAllData rejected because player context is null. save_type={}", static_cast<int>(chSaveType));
		return false;
	}
	if (!pPlayer->IsValid())
	{
		ToLogService("db", LogLevel::Error, "SaveAllData rejected because player context is invalid. db_cha_id={}, save_type={}", pPlayer->GetDBChaId(), static_cast<int>(chSaveType));
		return false;
	}
	CCharacter *pCha = pPlayer->GetMainCha();
	if (!pCha)
	{
		ToLogService("db", LogLevel::Error, "SaveAllData rejected because main character is null. db_cha_id={}, save_type={}", pPlayer->GetDBChaId(), static_cast<int>(chSaveType));
		return false;
	}
	DWORD atorID = pPlayer->GetDBChaId();

	CCharacter *pCCtrlCha = pPlayer->GetCtrlCha();
	if (!pCCtrlCha)
	{
		ToLogService("db", LogLevel::Error, "SaveAllData rejected because control character is null. db_cha_id={}, login_type={}, login_id={}, save_type={}",
			atorID, pPlayer->GetLoginChaType(), pPlayer->GetLoginChaID(), static_cast<int>(chSaveType));
		return false;
	}
	if (pPlayer->GetLoginChaType() == enumLOGIN_CHA_BOAT) // 
	{
		CCharacter *pCLogCha = pPlayer->GetBoat(pPlayer->GetLoginChaID());
		if (pCLogCha != pCCtrlCha) // 
		{
			pCCtrlCha->SetToMainCha();
			pCCtrlCha = pCha;
			if (pCLogCha)
				//LG("", " %s %s %s.\n", pCLogCha->GetLogName(), pCCtrlCha->GetLogName(), pCha->GetLogName());
				ToLogService("errors", LogLevel::Error, "SaveAllData rejected because boat login/control character mismatch. db_cha_id={}, login_type={}, login_id={}, logging character {}, control character {}, main character {}.", atorID, pPlayer->GetLoginChaType(), pPlayer->GetLoginChaID(), pCLogCha->GetLogName(), pCCtrlCha ? pCCtrlCha->GetLogName() : "", pCha->GetLogName());
			else
				//LG("", " %s %s %s.\n", "", pCCtrlCha->GetLogName(), pCha->GetLogName());
				ToLogService("errors", LogLevel::Error, "SaveAllData rejected because boat login/control character mismatch. db_cha_id={}, login_type={}, login_id={}, logging character {}, control character {}, main character {}.", atorID, pPlayer->GetLoginChaType(), pPlayer->GetLoginChaID(), "", pCCtrlCha ? pCCtrlCha->GetLogName() : "", pCha->GetLogName());
			return false;
		}
	}
	else
	{
		if (pCha != pCCtrlCha) // 
		{
			pCCtrlCha = pCha;
			//LG("", " %s %s %s.\n", pCCtrlCha->GetLogName(), pCCtrlCha->GetLogName(), pCha->GetLogName());
			ToLogService("errors", LogLevel::Error, "SaveAllData rejected because main/control character mismatch. db_cha_id={}, login_type={}, login_id={}, logging character {}, control character {}, main character {}.", atorID, pPlayer->GetLoginChaType(), pPlayer->GetLoginChaID(), pCCtrlCha ? pCCtrlCha->GetLogName() : "", pCCtrlCha ? pCCtrlCha->GetLogName() : "", pCha->GetLogName());
			return false;
		}
	}

	if(pCha)
	{
		//LG("enter_map", "%s .\n", pCha->GetLogName());
		ToLogService("map", "{} start configure save data.", pCha->GetLogName());

	}

	//char	szSaveCha[256] = "";
	char szSaveCha[256];
	strncpy_s( szSaveCha, sizeof(szSaveCha), RES_STRING(GM_GAMEDB_CPP_00013), _TRUNCATE );

	//char	szSaveChaFile[256] = "log\\.log";
	char szSaveChaFile[256];
	strncpy_s( szSaveChaFile, sizeof(szSaveChaFile), RES_STRING(GM_GAMEDB_CPP_00014), _TRUNCATE );

	char	szLogMsg[1024] = "";
	//FILE	*fp;
	//if (!(fp = fopen(szSaveChaFile, "r")))
	//	LG(szSaveCha, "\t\t\t\t\tSQL\tSQL[()]\t\t\n");
	//if (fp)
	//	fclose(fp);
	ULONGLONG	dwNowTick = GetSteadyTickMs();
	ULONGLONG	dwOldTick;
	ULONGLONG	dwTotalTick = 0;

	DWORD hp    = (long)pCha->getAttr(ATTR_HP);
	DWORD sp    = (long)pCha->getAttr(ATTR_SP);
	long long exp = static_cast<long long>(pCha->getAttr(ATTR_CEXP));

	const char *map	= pCCtrlCha->GetBirthMap();
	const char *main_map = pCha->GetBirthMap();
	DWORD map_x = pCha->GetShape().centre.x;
	DWORD map_y = pCha->GetShape().centre.y;
	DWORD radius= pCha->GetShape().radius;
	short angle = pCha->GetAngle();
	short degree= (short)pCha->getAttr(ATTR_LV);
	const char *job	= g_GetJobName((short)pCha->getAttr(ATTR_JOB));
	DWORD bomd	= (long)pCha->getAttr(ATTR_GD);
	DWORD ap	= (long)pCha->getAttr(ATTR_AP);
	DWORD tp	= (long)pCha->getAttr(ATTR_TP);
	DWORD str	= (long)pCha->getAttr(ATTR_BSTR);
	DWORD dex	= (long)pCha->getAttr(ATTR_BDEX);
	DWORD agi	= (long)pCha->getAttr(ATTR_BAGI);
	DWORD con	= (long)pCha->getAttr(ATTR_BCON);
	DWORD sta	= (long)pCha->getAttr(ATTR_BSTA);
	DWORD luk	= (long)pCha->getAttr(ATTR_BLUK);

	DWORD sail_lv		= (long)pCha->getAttr(ATTR_SAILLV);
	long long sail_exp = static_cast<long long>(pCha->getAttr(ATTR_CSAILEXP));
	long long sail_left_exp = static_cast<long long>(pCha->getAttr(ATTR_CLEFT_SAILEXP));
	DWORD live_lv		= (long)pCha->getAttr(ATTR_LIFELV);
	long long live_exp = static_cast<long long>(pCha->getAttr(ATTR_CLIFEEXP));
	DWORD live_tp		= (long)pCha->getAttr(ATTR_LIFETP);
    
    DWORD nLocked       = pCha->m_CKitbag.GetPwdLockState();

	DWORD dwCredit		= (long)pCha->GetCredit();
	DWORD dwStoreItemID = pCha->GetStoreItemID();

	int chaIMP			= pCha->GetIMP();

	char  pk_ctrl = pCha->IsInPK();
	dwOldTick = dwNowTick;
	dwNowTick = GetSteadyTickMs();
	dwTotalTick += dwNowTick - dwOldTick;
	if (_snprintf_s(szLogMsg + strlen(szLogMsg), sizeof(szLogMsg) - strlen(szLogMsg), _TRUNCATE, "%4llu", dwNowTick - dwOldTick) < 0)
	{
		ToLogService("map", "perf log format overflow: save look data. db_cha_id={}, save_type={}", atorID, static_cast<int>(chSaveType));
	}
	//LG("enter_map", ".\n");

	std::string g_lookStr;
	if(!LookData2String(pCha->m_SChaPart, g_lookStr))
	{
		ToLogService("map", "character {}\tsave data (surface) error! db_cha_id={}, save_type={}", pCha->GetLogName(), atorID, static_cast<int>(chSaveType));
		return false;
	}
	strncpy_s(g_look, sizeof(g_look), g_lookStr.c_str(), _TRUNCATE);
	//LG("enter_map", ".\n");

	dwOldTick = dwNowTick;
	dwNowTick = GetSteadyTickMs();
	dwTotalTick += dwNowTick - dwOldTick;
	if (_snprintf_s(szLogMsg + strlen(szLogMsg), sizeof(szLogMsg) - strlen(szLogMsg), _TRUNCATE, "\t%4llu", dwNowTick - dwOldTick) < 0)
	{
		ToLogService("map", "perf log format overflow: save skill data. db_cha_id={}, save_type={}", atorID, static_cast<int>(chSaveType));
	}

	g_skillbag[0] = 0;
	if (!SkillBagData2String(&pCha->m_CSkillBag, g_skillbag, defSKILLBAG_DATA_STRING_LEN))
	{
		//LG("enter_map", "%s\t!\n", pCha->GetLogName());
		ToLogService("map", "character {}\tsave data(skill) error! db_cha_id={}, save_type={}", pCha->GetLogName(), atorID, static_cast<int>(chSaveType));
		return false;
	}
	//LG("enter_map", ".\n");

	dwOldTick = dwNowTick;
	dwNowTick = GetSteadyTickMs();
	dwTotalTick += dwNowTick - dwOldTick;
	if (_snprintf_s(szLogMsg + strlen(szLogMsg), sizeof(szLogMsg) - strlen(szLogMsg), _TRUNCATE, "\t%4llu", dwNowTick - dwOldTick) < 0)
	{
		ToLogService("map", "perf log format overflow: save shortcut data. db_cha_id={}, save_type={}", atorID, static_cast<int>(chSaveType));
	}

	g_shortcut[0] = 0;
	if (!ShortcutData2String(&pCha->m_CShortcut, g_shortcut, defSHORTCUT_DATA_STRING_LEN))
	{
		//LG("enter_map", "%s\t!\n", pCha->GetLogName());
		ToLogService("map", "character {}\tsave data(shortcut)error! db_cha_id={}, save_type={}", pCha->GetLogName(), atorID, static_cast<int>(chSaveType));
		return false;
	}
	//LG("enter_map", ".\n");

	dwOldTick = dwNowTick;
	dwNowTick = GetSteadyTickMs();
	dwTotalTick += dwNowTick - dwOldTick;
	if (_snprintf_s(szLogMsg + strlen(szLogMsg), sizeof(szLogMsg) - strlen(szLogMsg), _TRUNCATE, "\t%4llu", dwNowTick - dwOldTick) < 0)
	{
		ToLogService("map", "perf log format overflow: save quest data. db_cha_id={}, save_type={}", atorID, static_cast<int>(chSaveType));
	}

	// 
	memset( g_szMisInfo, 0, ROLE_MAXSIZE_DBMISSION );
	if( !pPlayer->MisGetData( g_szMisInfo, ROLE_MAXSIZE_DBMISSION - 1 ) )
	{
		//pCha->SystemNotice( "!ID = %d", pCha->GetID() );
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00015), pCha->GetID() );
		//LG(szDBLog, "[ID: %d\tNAME: %s]!ID = %d\n", atorID, pCha->GetName(), pCha->GetID() );
		ToLogService("db", LogLevel::Error, "save character[ID: {}\tNAME: {}]data info, Get mission data error! ID = {}, save_type={}", atorID, pCha->GetName(), pCha->GetID(), static_cast<int>(chSaveType));
	}
	//LG("enter_map", "1.\n");

	memset( g_szRecord, 0, ROLE_MAXSIZE_DBRECORD );
	if( !pPlayer->MisGetRecord( g_szRecord, ROLE_MAXSIZE_DBRECORD - 1 ) )
	{
		//pCha->SystemNotice( "!ID = %d", pCha->GetID() );
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00015), pCha->GetID() );
		//LG(szDBLog, "[ID: %d\tNAME: %s]!ID = %d\n", atorID, pCha->GetName(), pCha->GetID() );
		ToLogService("db", LogLevel::Error, "save character[ID: {}\tNAME: {}]data info, Get mission history data error! ID = {}, save_type={}", atorID, pCha->GetName(), pCha->GetID(), static_cast<int>(chSaveType));
	}
	//LG("enter_map", "2.\n");

	memset( g_szTrigger, 0, ROLE_MAXSIZE_DBTRIGGER );
	if( !pPlayer->MisGetTrigger( g_szTrigger, ROLE_MAXSIZE_DBTRIGGER - 1 ) )
	{
		//pCha->SystemNotice( "!ID = %d", pCha->GetID() );
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00016), pCha->GetID() );
		//LG(szDBLog, "[ID: %d\tNAME: %s]!ID = %d\n", atorID, pCha->GetName(), pCha->GetID() );
		ToLogService("db", LogLevel::Error, "save character[ID: {}\tNAME: {}]data info, Get mission trigger data error! ID = {}, save_type={}", atorID, pCha->GetName(), pCha->GetID(), static_cast<int>(chSaveType));
	}
	//LG("enter_map", "3.\n");

	memset( g_szMisCount, 0, ROLE_MAXSIZE_DBMISCOUNT );
	if( !pPlayer->MisGetMissionCount( g_szMisCount, ROLE_MAXSIZE_DBMISCOUNT - 1 ) )
	{
		//pCha->SystemNotice( "!ID = %d", pCha->GetID() );
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00017), pCha->GetID() );
		//LG(szDBLog, "[ID: %d\tNAME: %s]!ID = %d\n", atorID, pCha->GetName(), pCha->GetID() );
		ToLogService("db", LogLevel::Error, "save character[ID: {}\tNAME: {}]data info, Get randomicity mission take count of data error! ID = {}, save_type={}", atorID, pCha->GetName(), pCha->GetID(), static_cast<int>(chSaveType));
	}
	//LG("enter_map", "4.\n");

	const char	*szBirthName = pCha->GetBirthCity();
	//dwOldTick = dwNowTick;
	//dwNowTick = GetTickCount();
	//dwTotalTick += dwNowTick - dwOldTick;

	char	szLoginCha[50];
	if (_snprintf_s(szLoginCha, sizeof(szLoginCha), _TRUNCATE, "%u,%u", pPlayer->GetLoginChaType(), pPlayer->GetLoginChaID()) < 0)
	{
		ToLogService("map", "login cha info format overflow. db_cha_id={}, login_type={}, login_id={}, save_type={}", atorID, pPlayer->GetLoginChaType(), pPlayer->GetLoginChaID(), static_cast<int>(chSaveType));
	}

	char skillState[defSSTATE_DATE_STRING_LIN] = {};
	if (chSaveType == enumSAVE_TYPE_OFFLINE) // 
	{
		SStateData2String(pCha, skillState, defSSTATE_DATE_STRING_LIN, chSaveType);
	}
	else if (!SStateData2String(pCha, skillState, defSSTATE_DATE_STRING_LIN, chSaveType))
	{
		ToLogService("map", "character {}\tsave data(skill state) error! db_cha_id={}, save_type={}", pCha->GetLogName(), atorID, static_cast<int>(chSaveType));
		return false;
	}

	// Add by lark.li 20080723 begin
	memset(g_extendAttr, 0 , ROLE_MAXSIZE_DBMISCOUNT);
	if(!ChaExtendAttr2String(pCha, g_extendAttr, ROLE_MAXSIZE_DBMISCOUNT))
	{
		ToLogService("map", "character {}\tsave data (extend attr) error! db_cha_id={}, save_type={}", pCha->GetLogName(), atorID, static_cast<int>(chSaveType));
		return false;
	}

	// End
	const std::string mapText = map ? map : "";
	const std::string mainMapText = main_map ? main_map : "";
	const std::string jobText = job ? job : "";
	const std::string lookText = g_look;
	const std::string skillBagText = g_skillbag;
	const std::string shortcutText = g_shortcut;
	const std::string missionText = g_szMisInfo;
	const std::string recordText = g_szRecord;
	const std::string triggerText = g_szTrigger;
	const std::string misCountText = g_szMisCount;
	const std::string birthNameText = szBirthName ? szBirthName : "";
	const std::string loginChaText = szLoginCha;
	const std::string skillStateText = skillState;
	const std::string extendAttrText = g_extendAttr;
	const size_t serializedPayloadLength = mapText.size() + mainMapText.size() + jobText.size() +
		lookText.size() + skillBagText.size() + shortcutText.size() + missionText.size() +
		recordText.size() + triggerText.size() + misCountText.size() + birthNameText.size() +
		loginChaText.size() + skillStateText.size() + extendAttrText.size();

	bool bWithPos = false;
	if (pCCtrlCha->GetSubMap())
		bWithPos = pCCtrlCha->GetSubMap()->CanSavePos();
	char sql[4096] = {};
	if (bWithPos)
	{
		if (_snprintf_s(sql, sizeof(sql), _TRUNCATE, "update %s set "
					"hp=?, sp=?, exp=?, map=?, main_map=?, map_x=?, map_y=?, radius=?, angle=?, pk_ctrl=?, degree=?, job=?, bomd=?, ap=?, tp=?, str=?, dex=?, agi=?, con=?, sta=?, luk=?, olhe=?, skillbag=?, "
					"shortcut=?, mission=?, misrecord=?, mistrigger=?, miscount=?, birth=?, login_cha=?, "
					"sail_lv=?, sail_exp=?, sail_left_exp=?, live_lv=?, live_exp=?, live_tp=?, kb_locked=?, credit=?, store_item=?, skill_state=?, extend=?, IMP=? "
					"where atorID=?",
					_get_table()) < 0)
		{
			ToLogService("map", "SQL statement format overflow while building SaveAllData update with position. db_cha_id={}, save_type={}", atorID, static_cast<int>(chSaveType));
			return false;
		}
	}
	else
	{
		if (_snprintf_s(sql, sizeof(sql), _TRUNCATE, "update %s set "
					"hp=?, sp=?, exp=?, radius=?, pk_ctrl=?, degree=?, job=?, bomd=?, ap=?, tp=?, str=?, dex=?, agi=?, con=?, sta=?, luk=?, olhe=?, skillbag=?, "
					"shortcut=?, mission=?, misrecord=?, mistrigger=?, miscount=?, birth=?, login_cha=?, "
					"sail_lv=?, sail_exp=?, sail_left_exp=?, live_lv=?, live_exp=?, live_tp=?, kb_locked=?, credit=?, store_item=?, skill_state=?, extend=?, IMP=? "
					"where atorID=?",
					_get_table()) < 0)
		{
			ToLogService("map", "SQL statement format overflow while building SaveAllData update without position. db_cha_id={}, save_type={}", atorID, static_cast<int>(chSaveType));
			return false;
		}
	}

	SQLLEN affectedRows = 0;
	const bool executed = ExecutePreparedNonQuery(_db, _hdbc, sql, "SaveAllData",
		[&](OdbcParamBinder& binder) {
			bool ok = binder.BindInt(static_cast<SQLINTEGER>(hp), "SaveAllData") &&
				binder.BindInt(static_cast<SQLINTEGER>(sp), "SaveAllData") &&
				binder.BindBigInt(static_cast<SQLBIGINT>(exp), "SaveAllData");
			if (bWithPos)
			{
				ok = ok &&
					binder.BindText(mapText, "SaveAllData") &&
					binder.BindText(mainMapText, "SaveAllData") &&
					binder.BindInt(static_cast<SQLINTEGER>(map_x), "SaveAllData") &&
					binder.BindInt(static_cast<SQLINTEGER>(map_y), "SaveAllData");
			}
			ok = ok && binder.BindInt(static_cast<SQLINTEGER>(radius), "SaveAllData");
			if (bWithPos)
			{
				ok = ok && binder.BindInt(static_cast<SQLINTEGER>(angle), "SaveAllData");
			}
			return ok &&
				binder.BindInt(static_cast<SQLINTEGER>(pk_ctrl), "SaveAllData") &&
				binder.BindInt(static_cast<SQLINTEGER>(degree), "SaveAllData") &&
				binder.BindText(jobText, "SaveAllData") &&
				binder.BindInt(static_cast<SQLINTEGER>(bomd), "SaveAllData") &&
				binder.BindInt(static_cast<SQLINTEGER>(ap), "SaveAllData") &&
				binder.BindInt(static_cast<SQLINTEGER>(tp), "SaveAllData") &&
				binder.BindInt(static_cast<SQLINTEGER>(str), "SaveAllData") &&
				binder.BindInt(static_cast<SQLINTEGER>(dex), "SaveAllData") &&
				binder.BindInt(static_cast<SQLINTEGER>(agi), "SaveAllData") &&
				binder.BindInt(static_cast<SQLINTEGER>(con), "SaveAllData") &&
				binder.BindInt(static_cast<SQLINTEGER>(sta), "SaveAllData") &&
				binder.BindInt(static_cast<SQLINTEGER>(luk), "SaveAllData") &&
				binder.BindText(lookText, "SaveAllData") &&
				binder.BindText(skillBagText, "SaveAllData") &&
				binder.BindText(shortcutText, "SaveAllData") &&
				binder.BindText(missionText, "SaveAllData") &&
				binder.BindText(recordText, "SaveAllData") &&
				binder.BindText(triggerText, "SaveAllData") &&
				binder.BindText(misCountText, "SaveAllData") &&
				binder.BindText(birthNameText, "SaveAllData") &&
				binder.BindText(loginChaText, "SaveAllData") &&
				binder.BindInt(static_cast<SQLINTEGER>(sail_lv), "SaveAllData") &&
				binder.BindBigInt(static_cast<SQLBIGINT>(sail_exp), "SaveAllData") &&
				binder.BindBigInt(static_cast<SQLBIGINT>(sail_left_exp), "SaveAllData") &&
				binder.BindInt(static_cast<SQLINTEGER>(live_lv), "SaveAllData") &&
				binder.BindBigInt(static_cast<SQLBIGINT>(live_exp), "SaveAllData") &&
				binder.BindInt(static_cast<SQLINTEGER>(live_tp), "SaveAllData") &&
				binder.BindInt(static_cast<SQLINTEGER>(nLocked), "SaveAllData") &&
				binder.BindInt(static_cast<SQLINTEGER>(dwCredit), "SaveAllData") &&
				binder.BindInt(static_cast<SQLINTEGER>(dwStoreItemID), "SaveAllData") &&
				binder.BindText(skillStateText, "SaveAllData") &&
				binder.BindText(extendAttrText, "SaveAllData") &&
				binder.BindInt(static_cast<SQLINTEGER>(chaIMP), "SaveAllData") &&
				binder.BindInt(static_cast<SQLINTEGER>(atorID), "SaveAllData");
		},
		affectedRows);
	if (!executed)
	{
		ToLogService("map", "character {}\tprepared save failed! db_cha_id={}, save_type={}, payload_length={}",
			pCha->GetLogName(), atorID, static_cast<int>(chSaveType), serializedPayloadLength);
		return false;
	}
	if (affectedRows == 0)
	{
		//LG("enter_map", "%u!\n", atorID);
		ToLogService("map", "Database couldn't find the character {} during SaveAllData. log_name={}, save_type={}", atorID, pCha->GetLogName(), static_cast<int>(chSaveType));
		return false;
	}
	if (affectedRows != 1)
	{
		ToLogService("map", "SaveAllData affected unexpected row-count. db_cha_id={}, log_name={}, save_type={}, affected_rows={}",
			atorID, pCha->GetLogName(), static_cast<int>(chSaveType), static_cast<long long>(affectedRows));
		return false;
	}

	//game_db.UpdateIMP(pPlayer);

	//LG("enter_map", "SQL.\n");

	dwOldTick = dwNowTick;
	dwNowTick = GetSteadyTickMs();
	dwTotalTick += dwNowTick - dwOldTick;
	if (_snprintf_s(szLogMsg + strlen(szLogMsg), sizeof(szLogMsg) - strlen(szLogMsg), _TRUNCATE, "\t%7llu[%10u]", dwNowTick - dwOldTick, static_cast<unsigned long>(serializedPayloadLength)) < 0)
	{
		ToLogService("map", "perf log format overflow: payload length. db_cha_id={}, save_type={}, payload_length={}", atorID, static_cast<int>(chSaveType), serializedPayloadLength);
	}
	if (_snprintf_s(szLogMsg + strlen(szLogMsg), sizeof(szLogMsg) - strlen(szLogMsg), _TRUNCATE, "\t%6llu", dwTotalTick) < 0)
	{
		ToLogService("map", "perf log format overflow: total tick. db_cha_id={}, save_type={}, total_tick={}", atorID, static_cast<int>(chSaveType), dwTotalTick);
	}
	if (_snprintf_s(szLogMsg + strlen(szLogMsg), sizeof(szLogMsg) - strlen(szLogMsg), _TRUNCATE, "\t%s\n", pCha->GetLogName()) < 0)
	{
		ToLogService("map", "perf log format overflow: char name. db_cha_id={}, save_type={}, log_name={}", atorID, static_cast<int>(chSaveType), pCha->GetLogName());
	}
	//LG(szSaveCha, szLogMsg);

	//pCha->SystemNotice(" %d %s [%d,%d] %s.\n", pCha->m_CChaAttr.GetAttr(ATTR_LV), pCha->GetBirthMap(), pCha->GetPos().x, pCha->GetPos().y, pCha->GetBirthCity());
	//LG("enter_map", ".\n", pCha->GetLogName());
	ToLogService("map", "save the main character whole data succeed! log_name={}, db_cha_id={}, save_type={}, with_pos={}, statement_length={}, payload_length={}",
		pCha->GetLogName(), atorID, static_cast<int>(chSaveType), bWithPos, strlen(sql), serializedPayloadLength);

	return true;
}

bool CTableCha::SavePos(CPlayer *pPlayer)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "SavePos requested. has_player={}", pPlayer ? 1 : 0);
	if(!pPlayer)
	{
		ToLogService("db", LogLevel::Error, "SavePos rejected because player context is null.");
		return false;
	}
	if (!pPlayer->IsValid())
	{
		ToLogService("db", LogLevel::Error, "SavePos rejected because player context is invalid. db_cha_id={}", pPlayer->GetDBChaId());
		return false;
	}
	CCharacter *pCha = pPlayer->GetMainCha();
	CCharacter *pCCtrlCha = pPlayer->GetCtrlCha();
	if (!pCha)
	{
		ToLogService("db", LogLevel::Error, "SavePos rejected because main character is null. db_cha_id={}", pPlayer->GetDBChaId());
		return false;
	}
	if (!pCCtrlCha)
	{
		ToLogService("db", LogLevel::Error, "SavePos rejected because control character is null. db_cha_id={}, log_name={}", pPlayer->GetDBChaId(), pCha->GetLogName());
		return false;
	}
	DWORD atorID = pPlayer->GetDBChaId();

	const std::string escapedMap = EscapeSqlLiteral(pCCtrlCha->GetBirthMap());
	const std::string escapedMainMap = EscapeSqlLiteral(pCha->GetBirthMap());

	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE, "update %s set \
				map='%s', main_map='%s', map_x=%d, map_y=%d, angle=%d \
				where atorID=%d", \
				_get_table(), \
				escapedMap.c_str(), escapedMainMap.c_str(), pCha->GetPos().x, pCha->GetPos().y, pCha->GetAngle(), \
				atorID) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "SQL sentence length slop over while building SavePos update. db_cha_id={}, log_name={}, ctrl_map={}, main_map={}", atorID, pCha->GetLogName(), pCCtrlCha->GetBirthMap(), pCha->GetBirthMap());
		return false;
	}

	if (strlen(g_sql) >= SQL_MAXLEN)
	{
		//FILE	*pf = fopen("log\\SQL.txt", "a+");
		FILE	*pf = fopen("log\\SQLsentence_length_slopover.txt", "a+");
		if (pf)
		{
			fprintf(pf, "%s\n\n", g_sql);
			fclose(pf);
		}
		//LG("enter_map", "SQL!\n");
		ToLogService("map", "SQL sentence length slop over after SavePos SQL build. db_cha_id={}, log_name={}, sql_length={}", atorID, pCha->GetLogName(), strlen(g_sql));
		
		return false;
	}
	short sExec =  exec_sql_direct(g_sql);

	if (!DBOK(sExec))
	{
		//LG("enter_map", "%s\tSQL!\n", pCha->GetLogName());
		ToLogService("map", "character {}\tcarry out save position SQL sentence error! db_cha_id={}, exec_result={}", pCha->GetLogName(), atorID, sExec);
		return false;
	}
	if (DBNODATA(sExec))
	{
		//LG("enter_map", "%u!\n", atorID);
		ToLogService("map", "Database couldn't find the character{} during SavePos. log_name={}", atorID, pCha->GetLogName());
		return false;
	}
	if (get_affected_rows() != 1)
	{
		ToLogService("map", "character {}\tposition save affected unexpected row-count! db_cha_id={}, affected_rows={}", pCha->GetLogName(), atorID, get_affected_rows());
		return false;
	}

	ToLogService("map", "save position succeed! log_name={}, db_cha_id={}, ctrl_map={}, main_map={}, pos=({}, {}), angle={}", pCha->GetLogName(), atorID, pCCtrlCha->GetBirthMap(), pCha->GetBirthMap(), pCha->GetPos().x, pCha->GetPos().y, pCha->GetAngle());
	return true;
}

bool CTableCha::SaveMoney(CPlayer *pPlayer)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "SaveMoney requested. has_player={}", pPlayer ? 1 : 0);
	if(!pPlayer)
	{
		ToLogService("db", LogLevel::Error, "SaveMoney rejected because player context is null.");
		return false;
	}
	if (!pPlayer->IsValid())
	{
		ToLogService("db", LogLevel::Error, "SaveMoney rejected because player context is invalid. db_cha_id={}", pPlayer->GetDBChaId());
		return false;
	}
	CCharacter *pCha = pPlayer->GetMainCha();
	if (!pCha)
	{
		ToLogService("db", LogLevel::Error, "SaveMoney rejected because main character is null. db_cha_id={}", pPlayer->GetDBChaId());
		return false;
	}
	DWORD atorID = pPlayer->GetDBChaId();

	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE, "update %s set \
				bomd=%d \
				where atorID=%d", \
				_get_table(), \
				(int)pCha->getAttr(ATTR_GD), \
				atorID) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "SQL sentence length slop over while building SaveMoney update. db_cha_id={}, log_name={}, money={}", atorID, pCha->GetLogName(), static_cast<int>(pCha->getAttr(ATTR_GD)));
		return false;
	}

	if (strlen(g_sql) >= SQL_MAXLEN)
	{
		//FILE	*pf = fopen("log\\SQL.txt", "a+");
		FILE	*pf = fopen("log\\SQLsentence_length_slopover.txt", "a+");
		if (pf)
		{
			fprintf(pf, "%s\n\n", g_sql);
			fclose(pf);
		}
		//LG("enter_map", "SQL!\n");
		ToLogService("map", "SQL sentence length slop over after SaveMoney SQL build. db_cha_id={}, log_name={}, sql_length={}, money={}", atorID, pCha->GetLogName(), strlen(g_sql), static_cast<int>(pCha->getAttr(ATTR_GD)));
		return false;
	}
	short sExec =  exec_sql_direct(g_sql);

	if (!DBOK(sExec))
	{
		//LG("enter_map", "%s\tSQL!\n", pCha->GetLogName());
		ToLogService("map", "character {}\tcarry out save money SQL sentence error! db_cha_id={}, exec_result={}, money={}", pCha->GetLogName(), atorID, sExec, static_cast<int>(pCha->getAttr(ATTR_GD)));
		return false;
	}
	if (DBNODATA(sExec))
	{
		//LG("enter_map", "%u!\n", atorID);
		ToLogService("map", "Database couldn't find the character{} during SaveMoney. log_name={}, money={}", atorID, pCha->GetLogName(), static_cast<int>(pCha->getAttr(ATTR_GD)));
		return false;
	}
	if (get_affected_rows() != 1)
	{
		ToLogService("map", "character {}\tmoney save affected unexpected row-count! db_cha_id={}, affected_rows={}, money={}", pCha->GetLogName(), atorID, get_affected_rows(), static_cast<int>(pCha->getAttr(ATTR_GD)));
		return false;
	}

	ToLogService("map", "save money succeed! log_name={}, db_cha_id={}, money={}", pCha->GetLogName(), atorID, static_cast<int>(pCha->getAttr(ATTR_GD)));
	return true;
}

bool CTableCha::SaveKBagDBID(CPlayer *pPlayer)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "SaveKBagDBID requested. has_player={}", pPlayer ? 1 : 0);
	if(!pPlayer)
	{
		ToLogService("db", LogLevel::Error, "SaveKBagDBID rejected because player context is null.");
		return false;
	}
	if (!pPlayer->IsValid())
	{
		ToLogService("db", LogLevel::Error, "SaveKBagDBID rejected because player context is invalid. db_cha_id={}", pPlayer->GetDBChaId());
		return false;
	}
	CCharacter *pCha = pPlayer->GetMainCha();
	if (!pCha)
	{
		ToLogService("db", LogLevel::Error, "SaveKBagDBID rejected because main character is null. db_cha_id={}", pPlayer->GetDBChaId());
		return false;
	}
	DWORD atorID = pPlayer->GetDBChaId();

	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE, "update %s set \
				kitbag=%d \
				where atorID=%d", \
				_get_table(), \
				pCha->GetKitbagRecDBID(), \
				atorID) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "SQL sentence length slop over while building SaveKBagDBID update. db_cha_id={}, log_name={}, kitbag_dbid={}", atorID, pCha->GetLogName(), pCha->GetKitbagRecDBID());
		return false;
	}

	if (strlen(g_sql) >= SQL_MAXLEN)
	{
		//FILE	*pf = fopen("log\\SQL.txt", "a+");
		FILE	*pf = fopen("log\\SQLsentence_length_slopover.txt", "a+");
		if (pf)
		{
			fprintf(pf, "%s\n\n", g_sql);
			fclose(pf);
		}
		//LG("enter_map", "SQL!\n");
		ToLogService("map", "SQL sentence length slop over after SaveKBagDBID SQL build. db_cha_id={}, log_name={}, sql_length={}, kitbag_dbid={}", atorID, pCha->GetLogName(), strlen(g_sql), pCha->GetKitbagRecDBID());
		return false;
	}
	short sExec =  exec_sql_direct(g_sql);

	if (!DBOK(sExec))
	{
		//LG("enter_map", "%s\tSQL!\n", pCha->GetLogName());
		ToLogService("map", "character{}\tcarry out save kitbag indexical SQL sentence error! db_cha_id={}, exec_result={}, kitbag_dbid={}", pCha->GetLogName(), atorID, sExec, pCha->GetKitbagRecDBID());
		return false;
	}
	if (DBNODATA(sExec))
	{
		//LG("enter_map", "%u!\n", atorID);
		ToLogService("map", "Database couldn't find the character{} during SaveKBagDBID. log_name={}, kitbag_dbid={}", atorID, pCha->GetLogName(), pCha->GetKitbagRecDBID());
		return false;
	}
	if (get_affected_rows() != 1)
	{
		ToLogService("map", "character {}\tkitbag index save affected unexpected row-count! db_cha_id={}, affected_rows={}, kitbag_dbid={}", pCha->GetLogName(), atorID, get_affected_rows(), pCha->GetKitbagRecDBID());
		return false;
	}

	ToLogService("map", "save kitbag dbid succeed! log_name={}, db_cha_id={}, kitbag_dbid={}", pCha->GetLogName(), atorID, pCha->GetKitbagRecDBID());
	return true;
}

bool CTableCha::SaveKBagTmpDBID(CPlayer *pPlayer)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "SaveKBagTmpDBID requested. has_player={}", pPlayer ? 1 : 0);
    if(!pPlayer)
	{
		ToLogService("db", LogLevel::Error, "SaveKBagTmpDBID rejected because player context is null.");
		return false;
	}
	if (!pPlayer->IsValid())
	{
		ToLogService("db", LogLevel::Error, "SaveKBagTmpDBID rejected because player context is invalid. db_cha_id={}", pPlayer->GetDBChaId());
		return false;
	}
	CCharacter *pCha = pPlayer->GetMainCha();
	if (!pCha)
	{
		ToLogService("db", LogLevel::Error, "SaveKBagTmpDBID rejected because main character is null. db_cha_id={}", pPlayer->GetDBChaId());
		return false;
	}
	DWORD atorID = pPlayer->GetDBChaId();

	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE, "update %s set \
				kitbag_tmp=%d \
				where atorID=%d", \
				_get_table(), \
				pCha->GetKitbagTmpRecDBID(), \
				atorID) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "SQL sentence length slop over while building SaveKBagTmpDBID update. db_cha_id={}, log_name={}, kitbag_tmp_dbid={}", atorID, pCha->GetLogName(), pCha->GetKitbagTmpRecDBID());
		return false;
	}

	if (strlen(g_sql) >= SQL_MAXLEN)
	{
		//FILE	*pf = fopen("log\\SQL.txt", "a+");
		FILE	*pf = fopen("log\\SQLsentence_length_slopover.txt", "a+");
		if (pf)
		{
			fprintf(pf, "%s\n\n", g_sql);
			fclose(pf);
		}
		//LG("enter_map", "SQL!\n");
		ToLogService("map", "SQL sentence length slop over after SaveKBagTmpDBID SQL build. db_cha_id={}, log_name={}, sql_length={}, kitbag_tmp_dbid={}", atorID, pCha->GetLogName(), strlen(g_sql), pCha->GetKitbagTmpRecDBID());
		return false;
	}
	short sExec =  exec_sql_direct(g_sql);

	if (!DBOK(sExec))
	{
		//LG("enter_map", "%s\tSQL!\n", pCha->GetLogName());
		ToLogService("map", "character {}\tcarry out save temp kitbag indexical SQL sentence error! db_cha_id={}, exec_result={}, kitbag_tmp_dbid={}", pCha->GetLogName(), atorID, sExec, pCha->GetKitbagTmpRecDBID());
		return false;
	}
	if (DBNODATA(sExec))
	{
		//LG("enter_map", "%u!\n", atorID);
		ToLogService("map", "Database couldn't find the character{} during SaveKBagTmpDBID. log_name={}, kitbag_tmp_dbid={}", atorID, pCha->GetLogName(), pCha->GetKitbagTmpRecDBID());
		return false;
	}
	if (get_affected_rows() != 1)
	{
		ToLogService("map", "character {}\ttemp kitbag index save affected unexpected row-count! db_cha_id={}, affected_rows={}, kitbag_tmp_dbid={}", pCha->GetLogName(), atorID, get_affected_rows(), pCha->GetKitbagTmpRecDBID());
		return false;
	}

	ToLogService("map", "save temp kitbag dbid succeed! log_name={}, db_cha_id={}, kitbag_tmp_dbid={}", pCha->GetLogName(), atorID, pCha->GetKitbagTmpRecDBID());
	return true;
}

bool CTableCha::SaveKBState(CPlayer *pPlayer)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "SaveKBState requested. has_player={}", pPlayer ? 1 : 0);
    if(!pPlayer)
	{
		ToLogService("db", LogLevel::Error, "SaveKBState rejected because player context is null.");
		return false;
	}
	if (!pPlayer->IsValid())
	{
		ToLogService("db", LogLevel::Error, "SaveKBState rejected because player context is invalid. db_cha_id={}", pPlayer->GetDBChaId());
		return false;
	}
	CCharacter *pCha = pPlayer->GetMainCha();
	if (!pCha)
	{
		ToLogService("db", LogLevel::Error, "SaveKBState rejected because main character is null. db_cha_id={}", pPlayer->GetDBChaId());
		return false;
	}
	DWORD atorID = pPlayer->GetDBChaId();

    int iLocked = pCha->m_CKitbag.GetPwdLockState();
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE, "update %s set \
				kb_locked=%d \
				where atorID=%d", \
				_get_table(), \
				iLocked, \
				atorID) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "SQL sentence length slop over while building SaveKBState update. db_cha_id={}, log_name={}, kb_locked={}", atorID, pCha->GetLogName(), iLocked);
		return false;
	}

	if (strlen(g_sql) >= SQL_MAXLEN)
	{
		//FILE	*pf = fopen("log\\SQL.txt", "a+");
		FILE	*pf = fopen("log\\SQLsentence_length_slopover.txt", "a+");
		if (pf)
		{
			fprintf(pf, "%s\n\n", g_sql);
			fclose(pf);
		}
		//LG("enter_map", "SQL!\n");
		ToLogService("map", "SQL sentence length slop over after SaveKBState SQL build. db_cha_id={}, log_name={}, sql_length={}, kb_locked={}", atorID, pCha->GetLogName(), strlen(g_sql), iLocked);
		return false;
	}
	short sExec =  exec_sql_direct(g_sql);

	if (!DBOK(sExec))
	{
		//LG("enter_map", "%s\tSQL!\n", pCha->GetLogName());
		ToLogService("map", "character {}\tcarry out save kitbag lock state SQL sentence error! db_cha_id={}, exec_result={}, kb_locked={}", pCha->GetLogName(), atorID, sExec, iLocked);
		return false;
	}
	if (DBNODATA(sExec))
	{
		//LG("enter_map", "%u!\n", atorID);
		ToLogService("map", "Database couldn't find the character{} during SaveKBState. log_name={}, kb_locked={}", atorID, pCha->GetLogName(), iLocked);
		return false;
	}
	if (get_affected_rows() != 1)
	{
		ToLogService("map", "character {}\tkitbag lock-state save affected unexpected row-count! db_cha_id={}, affected_rows={}, kb_locked={}", pCha->GetLogName(), atorID, get_affected_rows(), iLocked);
		return false;
	}

	ToLogService("map", "save kitbag lock state succeed! log_name={}, db_cha_id={}, kb_locked={}", pCha->GetLogName(), atorID, iLocked);
	return true;
}

BOOL CTableCha::SaveStoreItemID(DWORD atorID, long lStoreItemID)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "SaveStoreItemID requested. ator_id={}, store_item_id={}", atorID, lStoreItemID);
	if(atorID == 0)
	{
		ToLogService("db", LogLevel::Error, "SaveStoreItemID rejected because atorID is 0. store_item_id={}", lStoreItemID);
		return false;
	}

	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE, "update %s set \
				   store_item=%d \
				   where atorID=%u", \
				   _get_table(), \
				   lStoreItemID, \
				   atorID) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "SQL sentence length slop over while building SaveStoreItemID update. db_cha_id={}, store_item_id={}", atorID, lStoreItemID);
		return false;
	}

	if (strlen(g_sql) >= SQL_MAXLEN)
	{
		//FILE	*pf = fopen("log\\SQL.txt", "a+");
		FILE	*pf = fopen("log\\SQLsentence_length_slopover.txt", "a+");
		if (pf)
		{
			fprintf(pf, "%s\n\n", g_sql);
			fclose(pf);
		}
		ToLogService("map", "SaveStoreItemID SQL_MAXLEN overflow. db_cha_id={}, store_item_id={}, sql_length={}", atorID, lStoreItemID, strlen(g_sql));
		return false;
	}
	short sExec =  exec_sql_direct(g_sql);

	if (!DBOK(sExec))
	{
		ToLogService("map", "SaveStoreItemID execute failed. db_cha_id={}, store_item_id={}, exec_result={}", atorID, lStoreItemID, sExec);
		return false;
	}
	if (DBNODATA(sExec))
	{
		ToLogService("map", "SaveStoreItemID returned DBNODATA. db_cha_id={}, store_item_id={}", atorID, lStoreItemID);
		return false;
	}
	if (get_affected_rows() != 1)
	{
		ToLogService("map", "SaveStoreItemID affected unexpected row-count! db_cha_id={}, store_item_id={}, affected_rows={}", atorID, lStoreItemID, get_affected_rows());
		return false;
	}

	ToLogService("map", "SaveStoreItemID succeeded. db_cha_id={}, store_item_id={}", atorID, lStoreItemID);
	return true;
}

BOOL CTableCha::AddMoney(DWORD atorID, long money)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTableCha::AddMoney requested. ator_id={}, money={}", atorID, money);
	if(atorID == 0)
	{
		ToLogService("db", LogLevel::Error, "AddMoney rejected because atorID is 0. money={}", money);
		return false;
	}

	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE, "update %s set \
				   bomd=bomd+%d \
				   where atorID=%u", \
				   _get_table(), \
				   money, \
				   atorID) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "SQL sentence length slop over while building AddMoney update. db_cha_id={}, money={}", atorID, money);
		return false;
	}

	if (strlen(g_sql) >= SQL_MAXLEN)
	{
		//FILE	*pf = fopen("log\\SQL.txt", "a+");
		FILE	*pf = fopen("log\\SQLsentence_length_slopover.txt", "a+");
		if (pf)
		{
			fprintf(pf, "%s\n\n", g_sql);
			fclose(pf);
		}
		ToLogService("map", "AddMoney SQL_MAXLEN overflow. db_cha_id={}, money={}, sql_length={}", atorID, money, strlen(g_sql));
		return false;
	}
	short sExec =  exec_sql_direct(g_sql);

	if (!DBOK(sExec))
	{
		ToLogService("map", "AddMoney execute failed. db_cha_id={}, money={}, exec_result={}", atorID, money, sExec);
		return false;
	}
	if (DBNODATA(sExec))
	{
		ToLogService("map", "AddMoney returned DBNODATA. db_cha_id={}, money={}", atorID, money);
		return false;
	}
	if (get_affected_rows() != 1)
	{
		ToLogService("map", "AddMoney affected unexpected row-count! db_cha_id={}, money={}, affected_rows={}", atorID, money, get_affected_rows());
		return false;
	}

	ToLogService("map", "AddMoney succeeded. db_cha_id={}, money={}", atorID, money);
	return true;
}

BOOL CTableCha::AddCreditByDBID(DWORD atorID, long lCredit)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "AddCreditByDBID requested. ator_id={}, credit={}", atorID, lCredit);
	if(atorID == 0)
	{
		ToLogService("db", LogLevel::Error, "AddCreditByDBID rejected because atorID is 0. credit={}", lCredit);
		return false;
	}

	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE, "update %s set \
				   credit=credit+%d \
				   where atorID=%u", \
				   _get_table(), \
				   lCredit, \
				   atorID) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "SQL sentence length slop over while building AddCreditByDBID update. db_cha_id={}, credit={}", atorID, lCredit);
		return false;
	}

	if (strlen(g_sql) >= SQL_MAXLEN)
	{
		//FILE	*pf = fopen("log\\SQL.txt", "a+");
		FILE	*pf = fopen("log\\SQLsentence_length_slopover.txt", "a+");
		if (pf)
		{
			fprintf(pf, "%s\n\n", g_sql);
			fclose(pf);
		}
		ToLogService("map", "AddCreditByDBID SQL_MAXLEN overflow. db_cha_id={}, credit={}, sql_length={}", atorID, lCredit, strlen(g_sql));
		return false;
	}
	short sExec =  exec_sql_direct(g_sql);

	if (!DBOK(sExec))
	{
		ToLogService("map", "AddCreditByDBID execute failed. db_cha_id={}, credit={}, exec_result={}", atorID, lCredit, sExec);
		return false;
	}
	if (DBNODATA(sExec))
	{
		ToLogService("map", "AddCreditByDBID returned DBNODATA. db_cha_id={}, credit={}", atorID, lCredit);
		return false;
	}
	if (get_affected_rows() != 1)
	{
		ToLogService("map", "AddCreditByDBID affected unexpected row-count! db_cha_id={}, credit={}, affected_rows={}", atorID, lCredit, get_affected_rows());
		return false;
	}

	ToLogService("map", "AddCreditByDBID succeeded. db_cha_id={}, credit={}", atorID, lCredit);
	return true;
}

BOOL CTableCha::IsChaOnline(DWORD atorID, BOOL &bOnline)
{
	ToLogService("map", "IsChaOnline requested. ator_id={}", atorID);
	if(atorID == 0)
	{
		ToLogService("db", LogLevel::Error, "IsChaOnline rejected because atorID is 0.");
		return false;
	}

	BOOL ret = false;

	long lMemAddr = 0;

	const char *sql_syntax = "select endeMem from %s where atorID = ?";
	char sql[SQL_MAXLEN];
	if (_snprintf_s(sql, sizeof(sql), _TRUNCATE, sql_syntax, _get_table()) < 0)
	{
		ToLogService("map", "SQL sentence length slop over while building IsChaOnline query. db_cha_id={}", atorID);
		bOnline = false;
		return false;
	}

	// 
	SQLRETURN sqlret = SQL_SUCCESS;
	std::lock_guard<std::recursive_mutex> dbLock(_db->connection_mutex());
	ScopedSqlStatement stmt(_hdbc);
	SQLHSTMT hstmt = stmt.get();

	try
	{
		sqlret = stmt.AllocResult();
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(_hdbc, SQL_HANDLE_DBC, sqlret);
			ToLogService("store", "IsChaOnline SQLAllocHandle failed. db_cha_id={}, sqlret={}", atorID, sqlret);

			throw 1;
		}

		sqlret = stmt.SetQueryTimeout();
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			ToLogService("store", "IsChaOnline SQLSetStmtAttr failed. db_cha_id={}, sqlret={}", atorID, sqlret);
			throw 2;
		}

		sqlret = SQLPrepare(hstmt, reinterpret_cast<SQLCHAR*>(sql), SQL_NTS);
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			ToLogService("store", "IsChaOnline SQLPrepare returned non-success. db_cha_id={}, sqlret={}", atorID, sqlret);
			throw 3;
		}

		SQLINTEGER atorIDParam = static_cast<SQLINTEGER>(atorID);
		SQLLEN atorIDInd = 0;
		sqlret = SQLBindParameter(hstmt, 1, SQL_PARAM_INPUT, SQL_C_SLONG, SQL_INTEGER,
			0, 0, &atorIDParam, 0, &atorIDInd);
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			throw 4;
		}

		sqlret = SQLExecute(hstmt);
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			ToLogService("store", "IsChaOnline SQLExecute returned non-success. db_cha_id={}, sqlret={}", atorID, sqlret);
			throw 5;
		}

		SqlIntColumn memAddrCol;
		sqlret = SQLBindCol(hstmt, 1, SQL_C_SLONG, &memAddrCol.value, sizeof(memAddrCol.value), &memAddrCol.length);
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			throw 6;
		}

		sqlret = SQLFetch(hstmt);
		if (DBOK(sqlret))
		{
			if (sqlret != SQL_SUCCESS)
			{
				handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			}
			lMemAddr = memAddrCol.isNull() ? 0 : static_cast<long>(memAddrCol.value);
		}
		else if (!DBNODATA(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			throw 7;
		}
		ret = true;
	}catch(int&e)
	{
		ToLogService("store", "IsChaOnline ODBC interface transfer error. db_cha_id={}, position_id={}", atorID, e);
	}catch (...)
	{
		ToLogService("store", "Unknown Exception raised when IsChaOnline. db_cha_id={}", atorID);
	}

	if(lMemAddr > 0)
	{
		bOnline = true;
		ToLogService("store", "IsChaOnline resolved online state. db_cha_id={}, endeMem={}", atorID, lMemAddr);
	}
	else
	{
		bOnline = false;
		ToLogService("store", "IsChaOnline resolved offline state. db_cha_id={}, endeMem={}", atorID, lMemAddr);
	}

	return ret;
}

Long CTableCha::GetChaAddr(DWORD atorID)
{
	ToLogService("map", "GetChaAddr requested. ator_id={}", atorID);
	if(atorID == 0)
	{
		ToLogService("db", LogLevel::Error, "GetChaAddr rejected because atorID is 0.");
		return 0;
	}

	long lMemAddr = 0;
	const char *sql_syntax = "select endeMem from %s where atorID = ?";
	char sql[SQL_MAXLEN];
	if (_snprintf_s(sql, sizeof(sql), _TRUNCATE, sql_syntax, _get_table()) < 0)
	{
		ToLogService("map", "SQL sentence length slop over while building GetChaAddr query. db_cha_id={}", atorID);
		return 0;
	}

	SQLRETURN sqlret = SQL_SUCCESS;
	std::lock_guard<std::recursive_mutex> dbLock(_db->connection_mutex());
	ScopedSqlStatement stmt(_hdbc);
	SQLHSTMT hstmt = stmt.get();

	try
	{
		sqlret = stmt.AllocResult();
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(_hdbc, SQL_HANDLE_DBC, sqlret);
			ToLogService("store", "GetChaAddr SQLAllocHandle failed. db_cha_id={}, sqlret={}", atorID, sqlret);

			throw 1;
		}
		sqlret = stmt.SetQueryTimeout();
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			ToLogService("store", "GetChaAddr SQLSetStmtAttr failed. db_cha_id={}, sqlret={}", atorID, sqlret);
			throw 2;
		}
		sqlret = SQLPrepare(hstmt, reinterpret_cast<SQLCHAR*>(sql), SQL_NTS);
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			ToLogService("store", "GetChaAddr SQLPrepare returned non-success. db_cha_id={}, sqlret={}", atorID, sqlret);
			throw 3;
		}
		SQLINTEGER atorIDParam = static_cast<SQLINTEGER>(atorID);
		SQLLEN atorIDInd = 0;
		sqlret = SQLBindParameter(hstmt, 1, SQL_PARAM_INPUT, SQL_C_SLONG, SQL_INTEGER,
			0, 0, &atorIDParam, 0, &atorIDInd);
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			throw 4;
		}

		sqlret = SQLExecute(hstmt);
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			ToLogService("store", "GetChaAddr SQLExecute returned non-success. db_cha_id={}, sqlret={}", atorID, sqlret);
			throw 5;
		}

		SqlIntColumn memAddrCol;
		sqlret = SQLBindCol(hstmt, 1, SQL_C_SLONG, &memAddrCol.value, sizeof(memAddrCol.value), &memAddrCol.length);
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			throw 6;
		}
		sqlret = SQLFetch(hstmt);
		if (DBOK(sqlret))
		{
			if (sqlret != SQL_SUCCESS)
			{
				handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			}
			lMemAddr = memAddrCol.isNull() ? 0 : static_cast<long>(memAddrCol.value);
		}
		else if (!DBNODATA(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			throw 7;
		}
	}
	catch(int&e)
	{
		ToLogService("store", "GetChaAddr ODBC interface transfer error. db_cha_id={}, position_id={}", atorID, e);
	}
	catch (...)
	{
		ToLogService("store", "Unknown Exception raised when GetChaAddr. db_cha_id={}", atorID);
	}
	ToLogService("store", "GetChaAddr resolved endeMem. db_cha_id={}, endeMem={}", atorID, lMemAddr);
	return lMemAddr;
}

bool CTableCha::SaveMMaskDBID(CPlayer *pPlayer)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "SaveMMaskDBID requested. has_player={}", pPlayer ? 1 : 0);
	if(!pPlayer)
	{
		ToLogService("db", LogLevel::Error, "SaveMMaskDBID rejected because player context is null.");
		return false;
	}
	if(!pPlayer->IsValid())
	{
		ToLogService("db", LogLevel::Error, "SaveMMaskDBID rejected because player context is invalid. db_cha_id={}", pPlayer->GetDBChaId());
		return false;
	}
	DWORD atorID = pPlayer->GetDBChaId();

	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE, "update %s set \
				map_mask=%d \
				where atorID=%d", \
				_get_table(), \
				pPlayer->GetMapMaskDBID(), \
				atorID) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "SQL sentence length slop over while building SaveMMaskDBID update. db_cha_id={}, map_mask={}", atorID, pPlayer->GetMapMaskDBID());
		return false;
	}

	if (strlen(g_sql) >= SQL_MAXLEN)
	{
		//FILE	*pf = fopen("log\\SQL.txt", "a+");
		FILE	*pf = fopen("log\\SQLsentence_length_slopover.txt", "a+");
		if (pf)
		{
			fprintf(pf, "%s\n\n", g_sql);
			fclose(pf);
		}
		ToLogService("map", "SaveMMaskDBID SQL_MAXLEN overflow. db_cha_id={}, map_mask={}, sql_length={}", atorID, pPlayer->GetMapMaskDBID(), strlen(g_sql));
		return false;
	}
	short sExec =  exec_sql_direct(g_sql);

	if (!DBOK(sExec))
	{
		ToLogService("map", "SaveMMaskDBID execute failed. db_cha_id={}, map_mask={}, exec_result={}", atorID, pPlayer->GetMapMaskDBID(), sExec);
		return false;
	}
	if (DBNODATA(sExec))
	{
		ToLogService("map", "SaveMMaskDBID returned DBNODATA. db_cha_id={}, map_mask={}", atorID, pPlayer->GetMapMaskDBID());
		return false;
	}
	if (get_affected_rows() != 1)
	{
		ToLogService("map", "SaveMMaskDBID affected unexpected row-count! db_cha_id={}, map_mask={}, affected_rows={}", atorID, pPlayer->GetMapMaskDBID(), get_affected_rows());
		return false;
	}

	ToLogService("map", "SaveMMaskDBID succeeded. db_cha_id={}, map_mask={}", atorID, pPlayer->GetMapMaskDBID());
	return true;
}

bool CTableCha::SaveBankDBID(CPlayer *pPlayer)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "SaveBankDBID requested. has_player={}", pPlayer ? 1 : 0);
	if(!pPlayer)
	{
		ToLogService("map", "SaveBankDBID rejected because player context is null");
		return false;
	}
	if(!pPlayer->IsValid())
	{
		ToLogService("map", "SaveBankDBID rejected because player context is invalid. db_cha_id={}", pPlayer->GetDBChaId());
		return false;
	}
	DWORD atorID = pPlayer->GetDBChaId();

	const short	csIDBufLen = 200;
	char	szIDBuf[csIDBufLen];
	if (!pPlayer->BankDBIDData2String(szIDBuf, csIDBufLen))
	{
		ToLogService("map", "SaveBankDBID failed while serializing bank ids. db_cha_id={}", atorID);
		return false;
	}

	const std::string escapedBankIds = EscapeSqlLiteral(szIDBuf);

	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE, "update %s set \
				bank='%s' \
				where atorID=%d", \
				_get_table(), \
				escapedBankIds.c_str(), \
				atorID) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "SQL sentence length slop over while building SaveBankDBID update. db_cha_id={}, bank_ids={}", atorID, escapedBankIds);
		return false;
	}

	if (strlen(g_sql) >= SQL_MAXLEN)
	{
		//FILE	*pf = fopen("log\\SQL.txt", "a+");
		FILE	*pf = fopen("log\\SQLsentence_length_slopover.txt", "a+");
		if (pf)
		{
			fprintf(pf, "%s\n\n", g_sql);
			fclose(pf);
		}
		//LG("enter_map", "SQL!\n");
		ToLogService("map", "SaveBankDBID SQL_MAXLEN overflow. db_cha_id={}, bank_ids={}, sql_length={}", atorID, escapedBankIds, strlen(g_sql));

		return false;
	}
	short sExec =  exec_sql_direct(g_sql);

	if (!DBOK(sExec))
	{
		//LG("enter_map", "%d\tSQL!\n", pPlayer->GetDBChaId());
		ToLogService("map", "SaveBankDBID execute failed. db_cha_id={}, bank_ids={}, exec_result={}", atorID, escapedBankIds, sExec);
		return false;
	}
	if (DBNODATA(sExec))
	{
		//LG("enter_map", "%u!\n", atorID);
		ToLogService("map", "SaveBankDBID returned DBNODATA. db_cha_id={}, bank_ids={}", atorID, escapedBankIds);
		return false;
	}
	if (get_affected_rows() != 1)
	{
		ToLogService("map", "SaveBankDBID affected unexpected row-count. db_cha_id={}, bank_ids={}, affected_rows={}", atorID, escapedBankIds, get_affected_rows());
		return false;
	}

	ToLogService("map", "SaveBankDBID succeeded. db_cha_id={}, bank_ids={}", atorID, escapedBankIds);
	return true;
}

bool CTableCha::SaveTableVer(DWORD atorID)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "SaveTableVer requested. ator_id={}", atorID);
	if (atorID == 0)
	{
		ToLogService("map", "SaveTableVer rejected because db_cha_id is zero. version={}", defCHA_TABLE_NEW_VER);
		return false;
	}
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE, "update %s set \
				version=%d \
				where atorID=%d", \
				_get_table(), \
				defCHA_TABLE_NEW_VER, \
				atorID) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "SQL sentence length slop over while building SaveTableVer update. db_cha_id={}, version={}", atorID, defCHA_TABLE_NEW_VER);
		return false;
	}

	short sExec =  exec_sql_direct(g_sql);

	if (!DBOK(sExec))
	{
		ToLogService("map", "SaveTableVer execute failed. db_cha_id={}, version={}, exec_result={}", atorID, defCHA_TABLE_NEW_VER, sExec);
		return FALSE;
	}
	if (DBNODATA(sExec))
	{
		ToLogService("map", "SaveTableVer returned DBNODATA. db_cha_id={}, version={}", atorID, defCHA_TABLE_NEW_VER);
		return FALSE;
	}
	if (get_affected_rows() != 1)
	{
		ToLogService("map", "SaveTableVer affected unexpected row-count. db_cha_id={}, version={}, affected_rows={}", atorID, defCHA_TABLE_NEW_VER, get_affected_rows());
		return FALSE;
	}

	ToLogService("map", "SaveTableVer succeeded. db_cha_id={}, version={}", atorID, defCHA_TABLE_NEW_VER);
	return true;
}

BOOL CTableCha::SaveMissionData(CPlayer *pPlayer, DWORD atorID)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "SaveMissionData requested. has_player={}, ator_id={}", pPlayer ? 1 : 0, atorID);
	if( !pPlayer )
	{
		ToLogService("db", LogLevel::Error, "SaveMissionData rejected because player context is null. db_cha_id={}", atorID);
		return FALSE;
	}
	CCharacter *pCha = pPlayer->GetMainCha();
	if( !pCha )
	{
		ToLogService("db", LogLevel::Error, "SaveMissionData rejected because main character is null. db_cha_id={}", atorID);
		return FALSE;
	}

	// 
	memset( g_szMisInfo, 0, ROLE_MAXSIZE_DBMISSION );
	if( !pPlayer->MisGetData( g_szMisInfo, ROLE_MAXSIZE_DBMISSION - 1 ) )
	{
		//pCha->SystemNotice( "SaveMissionData:!ID = %d", pCha->GetID() );
		//LG(szDBLog, "SaveMissionData:[ID: %d\tNAME: %s]!ID = %d\n", atorID, pCha->GetName(), pCha->GetID() );
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00018), pCha->GetID() );
		ToLogService("db", LogLevel::Error, "SaveMissionData: save character[ID: {}\tNAME: {}]data info, Get mission data error! ID = {}", atorID, pCha->GetName(), pCha->GetID());

	}

	memset( g_szRecord, 0, ROLE_MAXSIZE_DBRECORD );
	if( !pPlayer->MisGetRecord( g_szRecord, ROLE_MAXSIZE_DBRECORD - 1 ) )
	{
		//pCha->SystemNotice( "SaveMissionData:!ID = %d", pCha->GetID() );
		//LG(szDBLog, "SaveMissionData:[ID: %d\tNAME: %s]!ID = %d\n", atorID, pCha->GetName(), pCha->GetID() );
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00018), pCha->GetID() );
		ToLogService("db", LogLevel::Error, "SaveMissionData: save character[ID: {}\tNAME: {}]data info, Get mission history data error! ID = {}", atorID, pCha->GetName(), pCha->GetID());
	
	}

	memset( g_szTrigger, 0, ROLE_MAXSIZE_DBTRIGGER );
	if( !pPlayer->MisGetTrigger( g_szTrigger, ROLE_MAXSIZE_DBTRIGGER - 1 ) )
	{
		//pCha->SystemNotice( "SaveMissionData:!ID = %d", pCha->GetID() );
		//LG(szDBLog, "SaveMissionData:[ID: %d\tNAME: %s]!ID = %d\n", atorID, pCha->GetName(), pCha->GetID() );
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00019), pCha->GetID() );
		ToLogService("db", LogLevel::Error, "SaveMissionData: save character[ID: {}\tNAME: {}]data info, Get mission trigger data error! ID = {}", atorID, pCha->GetName(), pCha->GetID());

	}

	const std::string missionText = g_szMisInfo;
	const std::string recordText = g_szRecord;
	const std::string triggerText = g_szTrigger;
	char sql[512] = {};
	if (_snprintf_s(sql, sizeof(sql), _TRUNCATE, "update %s set mission=?, misrecord=?, mistrigger=? where atorID=?",
		_get_table()) < 0)
	{
		ToLogService("map", "SQL statement format overflow while building SaveMissionData update. db_cha_id={}, mission_length={}, record_length={}, trigger_length={}",
			atorID, missionText.size(), recordText.size(), triggerText.size());
		return FALSE;
	}

	SQLLEN affectedRows = 0;
	const bool executed = ExecutePreparedNonQuery(_db, _hdbc, sql, "SaveMissionData",
		[&](OdbcParamBinder& binder) {
			return binder.BindText(missionText, "SaveMissionData") &&
				binder.BindText(recordText, "SaveMissionData") &&
				binder.BindText(triggerText, "SaveMissionData") &&
				binder.BindInt(static_cast<SQLINTEGER>(atorID), "SaveMissionData");
		},
		affectedRows);
	if (!executed)
	{
		ToLogService("db", LogLevel::Error, "SaveMissionData execute failed. db_cha_id={}, character_id={}, character_name={}, payload_length={}",
			atorID, pCha->GetID(), pCha->GetName(), missionText.size() + recordText.size() + triggerText.size());
		return FALSE;
	}
	if (affectedRows == 0)
	{
		ToLogService("db", LogLevel::Error, "SaveMissionData returned DBNODATA. db_cha_id={}, character_id={}, character_name={}",
			atorID, pCha->GetID(), pCha->GetName());
		return FALSE;
	}
	if (affectedRows != 1)
	{
		ToLogService("db", LogLevel::Error, "SaveMissionData affected unexpected row-count. db_cha_id={}, character_id={}, character_name={}, affected_rows={}",
			atorID, pCha->GetID(), pCha->GetName(), static_cast<long long>(affectedRows));
		return FALSE;
	}

	ToLogService("db", LogLevel::Info, "SaveMissionData succeeded. db_cha_id={}, character_id={}, character_name={}",
		atorID, pCha->GetID(), pCha->GetName());
	return TRUE;
}

// Add by lark.li 20080521 begin
bool CTableLotterySetting::Init(void)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTableLotterySetting::Init requested. table={}", _get_table());
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE, "select section from %s where 1=2", _get_table()) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "SQL sentence length slop over while building LotterySetting init probe. table={}", _get_table());
		return false;
	}

	short sExec =  exec_sql_direct(g_sql);
	if (!DBOK(sExec))
	{
		//MessageBox(0, "(LotterySetting)", "", MB_OK);
		char buffer[255];
		if (_snprintf_s(buffer, sizeof(buffer), _TRUNCATE, RES_STRING(GM_GAMEDB_CPP_00001), "LotterySetting") < 0)
		{
			ToLogService("errors", "error message format overflow: LotterySetting");
		}
		ToLogService("map", "LotterySetting init execute failed. table={}, exec_result={}", _get_table(), sExec);
		MessageBox(0, buffer, RES_STRING(GM_GAMEDB_CPP_00002), MB_OK);
		return false;
	}

	ToLogService("map", "LotterySetting init succeeded. table={}", _get_table());
	return true;
}

bool CTableLotterySetting::GetCurrentIssue(int &issue)
{
	ToLogService("map", "GetCurrentIssue requested.");
	issue = -1;
	string buf[1]; 
	char param[] = "issue";
	char filter[80]; 
	if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "state  =%d", enumCURRENT) < 0)
	{
		ToLogService("map", "LotterySetting current issue filter build overflow. state={}", static_cast<int>(enumCURRENT));
		return false;
	}

	int r = _get_row(buf, 1, param, filter);
	int	r1 = get_affected_rows();
	if (DBOK(r) && r1 == 1)
	{
		if (!TryParseSqlIntLiteral(buf[0].c_str(), issue))
		{
			ToLogService("map", "LotterySetting current issue rejected malformed value. raw_issue={}", buf[0]);
			issue = -1;
			return false;
		}
		ToLogService("map", "LotterySetting current issue resolved. issue={}, affected_rows={}", issue, r1);
		return true;
	}

	ToLogService("map", "LotterySetting current issue lookup failed. get_row_result={}, affected_rows={}, filter={}", r, r1, filter);
    return false;
}

bool CTableLotterySetting::AddIssue(int issue)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "AddIssue requested. issue={}", issue);
	//insert into %s (section, issue, state, createdate, updatetime) values (%d, %d, %d, getdate(), getdate())

	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE,
		"insert into %s (section, issue, state, createdate, updatetime) values (%d, %d, %d, getdate(), getdate())",
		_get_table(), 1, issue, enumCURRENT) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "SQL sentence length slop over while building LotterySetting add issue insert. issue={}, state={}", issue, static_cast<int>(enumCURRENT));
		return false;
	}

	short sExec = exec_sql_direct( g_sql );
	if (!DBOK(sExec))
	{
		ToLogService("map", "LotterySetting add issue execute failed. issue={}, state={}, exec_result={}", issue, static_cast<int>(enumCURRENT), sExec);
		return false;
	}
	if (DBNODATA(sExec))
	{
		ToLogService("map", "LotterySetting add issue returned DBNODATA. issue={}, state={}", issue, static_cast<int>(enumCURRENT));
		return false;
	}

	if (get_affected_rows() != 1)
	{
		ToLogService("map", "LotterySetting add issue affected unexpected row-count. issue={}, state={}, affected_rows={}", issue, static_cast<int>(enumCURRENT), get_affected_rows());
		return false;
	}

	ToLogService("map", "LotterySetting add issue succeeded. issue={}, state={}", issue, static_cast<int>(enumCURRENT));
	return true;
}

bool CTableLotterySetting::DisuseIssue(int issue, int state)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "DisuseIssue requested. issue={}, state={}", issue, state);
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE,
		"update %s set state = %d, updatetime = getdate() where issue = %d",
		_get_table(), state, issue) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "SQL sentence length slop over while building LotterySetting disuse issue update. issue={}, state={}", issue, state);
		return false;
	}

	short sExec = exec_sql_direct( g_sql );

	if (!DBOK(sExec))
	{
		ToLogService("map", "LotterySetting disuse issue execute failed. issue={}, state={}, exec_result={}", issue, state, sExec);
		return false;
	}
	if (DBNODATA(sExec))
	{
		ToLogService("common", "lottery couldn't find the issue {}!", issue);
		return false;
	}
	if (get_affected_rows() != 1)
	{
		ToLogService("map", "LotterySetting disuse issue affected unexpected row-count. issue={}, state={}, affected_rows={}", issue, state, get_affected_rows());
		return false;
	}

	ToLogService("map", "LotterySetting disuse issue succeeded. issue={}, state={}", issue, state);
	return true;
}

bool CTableLotterySetting::SetWinItemNo(int issue, const char* itemno)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "SetWinItemNo requested. issue={}, has_itemno={}", issue, itemno ? 1 : 0);
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE,
		"update %s set itemno = ?, updatetime = getdate() where issue = ?",
		_get_table()) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "SQL sentence length slop over while building LotterySetting set win item update. issue={}, has_itemno={}", issue, itemno ? 1 : 0);
		return false;
	}

	std::lock_guard<std::recursive_mutex> dbLock(_db->connection_mutex());
	ScopedSqlStatement stmt(_hdbc);
	SQLHSTMT hstmt = stmt.get();
	SQLRETURN l_sqlret = stmt.AllocResult();
	if (!SQL_SUCCEEDED(l_sqlret))
	{
		handle_err(_hdbc, SQL_HANDLE_DBC, l_sqlret);
		ToLogService("map", "LotterySetting set win item statement allocation failed. issue={}, exec_result={}", issue, static_cast<int>(l_sqlret));
		return false;
	}

	bool updateOk = false;
	SQLLEN affectedRows = 0;
	SQLLEN itemNoLen = static_cast<SQLLEN>(strlen(itemno ? itemno : ""));
	SQLINTEGER issueParam = static_cast<SQLINTEGER>(issue);
	SQLLEN issueInd = 0;
	do
	{
		l_sqlret = stmt.SetQueryTimeout();
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, g_sql);
			break;
		}

		l_sqlret = SQLPrepare(hstmt, reinterpret_cast<SQLCHAR*>(g_sql), SQL_NTS);
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, g_sql);
			break;
		}

		l_sqlret = SQLBindParameter(hstmt, 1, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_VARCHAR,
			static_cast<SQLULEN>(itemNoLen), 0, const_cast<char*>(itemno ? itemno : ""), static_cast<SQLLEN>(itemNoLen + 1), &itemNoLen);
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, g_sql);
			break;
		}

		l_sqlret = SQLBindParameter(hstmt, 2, SQL_PARAM_INPUT, SQL_C_SLONG, SQL_INTEGER,
			0, 0, &issueParam, 0, &issueInd);
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, g_sql);
			break;
		}

		l_sqlret = SQLExecute(hstmt);
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, g_sql);
			break;
		}

		l_sqlret = SQLRowCount(hstmt, &affectedRows);
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, g_sql);
			break;
		}

		updateOk = affectedRows == 1;
	} while (0);

	if (!updateOk)
	{
		ToLogService("map", "LotterySetting set win item affected unexpected row-count or execute failed. issue={}, exec_result={}, affected_rows={}",
			issue, static_cast<int>(l_sqlret), static_cast<long long>(affectedRows));
		return false;
	}

	ToLogService("map", "LotterySetting set win item succeeded. issue={}, has_itemno={}", issue, itemno ? 1 : 0);
	return true;
}

bool CTableLotterySetting::GetWinItemNo(int issue, string& itemno)
{
	ToLogService("map", "GetWinItemNo requested. issue={}", issue);
	string buf[1]; 
	char param[] = "itemno";
	char filter[80]; 
	if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "state  =%d and issue = %d", enumCURRENT, issue) < 0)
	{
		ToLogService("map", "LotterySetting win item filter build overflow. issue={}, state={}", issue, static_cast<int>(enumCURRENT));
		return false;
	}

	int r = _get_row(buf, 1, param, filter);
	int	r1 = get_affected_rows();
	if (DBOK(r) && r1 > 0)
	{
		itemno = buf[0];
		ToLogService("map", "LotterySetting win item resolved. issue={}, itemno={}, affected_rows={}", issue, itemno, r1);
		return true;
	}

	ToLogService("map", "LotterySetting win item lookup failed. issue={}, get_row_result={}, affected_rows={}, filter={}", issue, r, r1, filter);
    return false;
}

bool CTableTicket::Init(void)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTableTicket::Init requested. table={}", _get_table());
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE, "select itemno from %s where 1=2", _get_table()) < 0)
	{
		ToLogService("map", "SQL sentence length slop over while building Ticket init probe. table={}", _get_table());
		g_sql[0] = '\0';
		return false;
	}

	short sExec =  exec_sql_direct(g_sql);
	if (!DBOK(sExec))
	{
		//MessageBox(0, "(Ticket)", "", MB_OK);
		char buffer[255];
		if (_snprintf_s(buffer, sizeof(buffer), _TRUNCATE, RES_STRING(GM_GAMEDB_CPP_00001), "Ticket") < 0)
		{
			ToLogService("errors", "error message format overflow: Ticket");
		}
		ToLogService("map", "Ticket init execute failed. table={}, exec_result={}", _get_table(), sExec);
		MessageBox(0, buffer, RES_STRING(GM_GAMEDB_CPP_00002), MB_OK);
		return false;
	}

	ToLogService("map", "Ticket init succeeded. table={}", _get_table());
	return true;
}

bool CTableTicket::AddTicket(int atorID, int issue, char itemno[6][2])
{
	ToLogService("map", "CTableTicket::AddTicket wildcard requested. ator_id={}, issue={}", atorID, issue);
	int index = -1;
	char no[10][6];

	for(int i=0; i<6; i++)
	{
		if (!IsTicketCharAllowed(itemno[i][0]))
		{
			ToLogService("map", "CTableTicket::AddTicket rejected malformed ticket character. ator_id={}, issue={}, index={}, value={}",
				atorID, issue, i, static_cast<int>(itemno[i][0]));
			return false;
		}
		if(IsTicketWildcard(itemno[i][0]))
		{
			if (index >= 0)
			{
				ToLogService("map", "CTableTicket::AddTicket rejected multiple wildcard ticket. ator_id={}, issue={}, first_index={}, second_index={}",
					atorID, issue, index, i);
				return false;
			}
			index = i;
		}
	}

	if(index >= 0)
	{
		bool success = true;
		for(int i=0;i<10;i++)
		{
			for(int j=0;j<6;j++)
			{
				if(j == index)
					no[i][j] = '0' + i;
				else
					no[i][j] = itemno[j][0];
			}
		}

		std::lock_guard<std::recursive_mutex> dbLock(_db->connection_mutex());
		if (!begin_tran())
		{
			ToLogService("map", "CTableTicket::AddTicket wildcard rejected because transaction begin failed. ator_id={}, issue={}", atorID, issue);
			return false;
		}

		for(int i=0;i<10;i++)
		{
			if (!AddTicket(atorID, issue, no[i][0], no[i][1], no[i][2], no[i][3], no[i][4], no[i][5], 0))
			{
				ToLogService("map", "CTableTicket::AddTicket wildcard insert failed; rolling back batch. ator_id={}, issue={}, expansion_index={}",
					atorID, issue, i);
				success = false;
				break;
			}
		}

		if (!success)
		{
			rollback();
			return false;
		}

		if (!commit_tran())
		{
			ToLogService("map", "CTableTicket::AddTicket wildcard commit failed; rolling back batch. ator_id={}, issue={}", atorID, issue);
			rollback();
			return false;
		}

		return success;
	}

	return AddTicket(atorID, issue, itemno[0][0], itemno[1][0], itemno[2][0], itemno[3][0], itemno[4][0], itemno[5][0]);
}

bool CTableTicket::AddTicket(int atorID, int issue, char itemno1, char itemno2, char itemno3, char itemno4, char itemno5, char itemno6, int real)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTableTicket::AddTicket direct requested. ator_id={}, issue={}, real={}", atorID, issue, real);
	char itemNoRaw[7] = { itemno1, itemno2, itemno3, itemno4, itemno5, itemno6, '\0' };
	int wildcardCount = 0;
	for (int i = 0; i < 6; ++i)
	{
		if (IsTicketWildcard(itemNoRaw[i]))
		{
			++wildcardCount;
		}
		else if (!IsTicketDigit(itemNoRaw[i]))
		{
			ToLogService("map", "CTableTicket::AddTicket direct rejected malformed ticket character. ator_id={}, issue={}, real={}, index={}, value={}",
				atorID, issue, real, i, static_cast<int>(itemNoRaw[i]));
			return false;
		}
	}
	if (wildcardCount != 0)
	{
		ToLogService("map", "CTableTicket::AddTicket direct rejected wildcard ticket storage. ator_id={}, issue={}, real={}, wildcard_count={}",
			atorID, issue, real, wildcardCount);
		return false;
	}
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE,
		"insert into %s (atorID, issue, itemno, real, buydate) values (?, ?, ?, ?, getdate())",
		_get_table()) < 0)
	{
		ToLogService("map", "SQL sentence length slop over while building Ticket add insert. db_cha_id={}, issue={}, real={}", atorID, issue, real);
		g_sql[0] = '\0';
		return false;
	}

	std::lock_guard<std::recursive_mutex> dbLock(_db->connection_mutex());
	ScopedSqlStatement stmt(_hdbc);
	SQLHSTMT hstmt = stmt.get();
	SQLRETURN l_sqlret = stmt.AllocResult();
	if (!SQL_SUCCEEDED(l_sqlret))
	{
		handle_err(_hdbc, SQL_HANDLE_DBC, l_sqlret);
		ToLogService("map", "Ticket add statement allocation failed. db_cha_id={}, issue={}, real={}, exec_result={}", atorID, issue, real, static_cast<int>(l_sqlret));
		return false;
	}

	bool insertOk = false;
	SQLLEN affectedRows = 0;
	SQLINTEGER atorIDParam = static_cast<SQLINTEGER>(atorID);
	SQLINTEGER issueParam = static_cast<SQLINTEGER>(issue);
	SQLINTEGER realParam = static_cast<SQLINTEGER>(real);
	SQLLEN atorIDInd = 0;
	SQLLEN issueInd = 0;
	SQLLEN itemNoLen = static_cast<SQLLEN>(strlen(itemNoRaw));
	SQLLEN realInd = 0;
	do
	{
		l_sqlret = stmt.SetQueryTimeout();
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, g_sql);
			break;
		}

		l_sqlret = SQLPrepare(hstmt, reinterpret_cast<SQLCHAR*>(g_sql), SQL_NTS);
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, g_sql);
			break;
		}

		l_sqlret = SQLBindParameter(hstmt, 1, SQL_PARAM_INPUT, SQL_C_SLONG, SQL_INTEGER,
			0, 0, &atorIDParam, 0, &atorIDInd);
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, g_sql);
			break;
		}

		l_sqlret = SQLBindParameter(hstmt, 2, SQL_PARAM_INPUT, SQL_C_SLONG, SQL_INTEGER,
			0, 0, &issueParam, 0, &issueInd);
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, g_sql);
			break;
		}

		l_sqlret = SQLBindParameter(hstmt, 3, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_VARCHAR,
			static_cast<SQLULEN>(itemNoLen), 0, itemNoRaw, static_cast<SQLLEN>(itemNoLen + 1), &itemNoLen);
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, g_sql);
			break;
		}

		l_sqlret = SQLBindParameter(hstmt, 4, SQL_PARAM_INPUT, SQL_C_SLONG, SQL_INTEGER,
			0, 0, &realParam, 0, &realInd);
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, g_sql);
			break;
		}

		l_sqlret = SQLExecute(hstmt);
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, g_sql);
			break;
		}

		l_sqlret = SQLRowCount(hstmt, &affectedRows);
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, g_sql);
			break;
		}

		insertOk = affectedRows == 1;
	} while (0);

	if (!insertOk)
	{
		ToLogService("map", "Ticket add failed or affected unexpected row-count. db_cha_id={}, issue={}, real={}, exec_result={}, affected_rows={}",
			atorID, issue, real, static_cast<int>(l_sqlret), static_cast<long long>(affectedRows));
		return false;
	}

	ToLogService("map", "Ticket add succeeded. db_cha_id={}, issue={}, real={}", atorID, issue, real);
	return true;
}

bool CTableTicket::IsExist(int issue, char* itemno)
{
	ToLogService("map", "CTableTicket::IsExist requested. issue={}, has_itemno={}", issue, itemno ? 1 : 0);
	if (!itemno)
		return false;

	string buf[1]; 
	char param[] = "count(*)";
	char filter[128];
	const std::string escapedItemNo = EscapeSqlLiteral(itemno);
	if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, " issue = %d and itemno  ='%s'", issue, escapedItemNo.c_str()) < 0)
	{
		ToLogService("map", "Ticket existence filter build overflow. issue={}, itemno={}", issue, escapedItemNo);
		return false;
	}

	int r = _get_row(buf, 1, param, filter);
	int	r1 = get_affected_rows();
	if (DBOK(r) && r1 > 0)
	{
		if(Str2Int(buf[0]) > 0)
		{
			ToLogService("map", "Ticket existence confirmed. issue={}, itemno={}, affected_rows={}", issue, escapedItemNo, r1);
			return true;
		}
	}

	ToLogService("map", "Ticket existence lookup returned no match. issue={}, itemno={}, get_row_result={}, affected_rows={}", issue, escapedItemNo, r, r1);
    return false;
}

bool CTableTicket::CalWinTicket(int issue, int max, string& itemno)
{
	ToLogService("map", "CTableTicket::CalWinTicket requested. issue={}, max={}", issue, max);
	int RANGE_MIN = 1;
    int RANGE_MAX = 2;

	// 2
	int probability = 0;
	if (!SecureRandomIntInclusive(RANGE_MIN, RANGE_MAX, probability))
	{
		ToLogService("map", "CTableTicket::CalWinTicket failed: secure RNG rejected probability draw. issue={}", issue);
		return false;
	}

	// 
	if(issue % probability == 0)
	{
		char sql[256];

		if (_snprintf_s(sql, sizeof(sql), _TRUNCATE,
			"SELECT top 10 * FROM\
						(\
						SELECT     itemno, COUNT(*) AS num\
						FROM         Ticket\
						WHERE     (issue = %d) AND real = 0\
						GROUP BY itemno\
						) \
						AS A\
						WHERE num <= %d\
						ORDER BY num",
			issue, max) < 0)
		{
			return false;
		}

		vector< vector< string > > data;

		if (!getalldata(sql, data))
		{
			ToLogService("map", "CTableTicket::CalWinTicket failed: grouped-ticket lookup rejected. issue={}", issue);
			return false;
		}

		RANGE_MAX = (int)data.size();

		if(RANGE_MAX > 0)
		{
			int index = 0;
			if (!SecureRandomIntInclusive(0, RANGE_MAX - 1, index))
			{
				ToLogService("map", "CTableTicket::CalWinTicket failed: secure RNG rejected grouped-ticket index. issue={}, row_count={}", issue, RANGE_MAX);
				return false;
			}
			if (data[index].empty())
			{
				ToLogService("map", "CTableTicket::CalWinTicket failed: grouped-ticket row missing itemno. issue={}, index={}", issue, index);
				return false;
			}

			itemno = data[index][0];
			return true;

		}
	}

	char buffer[7];
	RANGE_MAX = 999999;
	char usedSql[128];
	if (_snprintf_s(usedSql, sizeof(usedSql), _TRUNCATE, "select itemno from %s where issue = %d", _get_table(), issue) < 0)
	{
		ToLogService("map", "CTableTicket::CalWinTicket failed: used-ticket SQL build overflow. issue={}", issue);
		return false;
	}
	std::vector<std::vector<std::string> > usedRows;
	if (!getalldata(usedSql, usedRows))
	{
		ToLogService("map", "CTableTicket::CalWinTicket failed: used-ticket lookup rejected. issue={}", issue);
		return false;
	}
	std::set<std::string> usedTickets;
	for (std::vector<std::vector<std::string> >::const_iterator it = usedRows.begin(); it != usedRows.end(); ++it)
	{
		if (!it->empty())
		{
			usedTickets.insert((*it)[0]);
		}
	}
	if (usedTickets.size() >= static_cast<size_t>(RANGE_MAX))
	{
		ToLogService("map", "CTableTicket::CalWinTicket failed: ticket space exhausted. issue={}, used_count={}", issue, static_cast<int>(usedTickets.size()));
		return false;
	}
	const int maxAttempts = 10000;

	for (int attempt = 0; attempt < maxAttempts; ++attempt)
	{
		int num = 0;
		if (!SecureRandomIntInclusive(RANGE_MIN, RANGE_MAX, num))
		{
			ToLogService("map", "CTableTicket::CalWinTicket failed: secure RNG rejected candidate draw. issue={}", issue);
			return false;
		}
		if (_snprintf_s(buffer, sizeof(buffer), _TRUNCATE, "%06d", num) < 0)
		{
			return false;
		}

		if(usedTickets.find(buffer) == usedTickets.end())
		{
			itemno = buffer;
			return true;
		}
	}

	for (int num = RANGE_MIN; num <= RANGE_MAX; ++num)
	{
		if (_snprintf_s(buffer, sizeof(buffer), _TRUNCATE, "%06d", num) < 0)
		{
			return false;
		}
		if (usedTickets.find(buffer) == usedTickets.end())
		{
			itemno = buffer;
			ToLogService("map", "CTableTicket::CalWinTicket resolved by in-memory linear fallback. issue={}, max={}, random_attempts={}, used_count={}",
				issue, max, maxAttempts, static_cast<int>(usedTickets.size()));
			return true;
		}
	}

	ToLogService("map", "CTableTicket::CalWinTicket exhausted in-memory candidate attempts. issue={}, max={}, random_attempts={}, used_count={}",
		issue, max, maxAttempts, static_cast<int>(usedTickets.size()));
	return false;			
}

bool CTableWinTicket::Init(void)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTableWinTicket::Init requested. table={}", _get_table());
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE, "select issue from %s where 1=2", _get_table()) < 0)
	{
		ToLogService("map", "SQL sentence length slop over while building WinTicket init probe. table={}", _get_table());
		g_sql[0] = '\0';
		return false;
	}

	short sExec =  exec_sql_direct(g_sql);
	if (!DBOK(sExec))
	{
		//MessageBox(0, "(WinTicket)", "", MB_OK);
		char buffer[255];
		if (_snprintf_s(buffer, sizeof(buffer), _TRUNCATE, RES_STRING(GM_GAMEDB_CPP_00001), "WinTicket") < 0)
		{
			ToLogService("errors", "error message format overflow: WinTicket");
		}
		ToLogService("map", "WinTicket init execute failed. table={}, exec_result={}", _get_table(), sExec);
		MessageBox(0, buffer, RES_STRING(GM_GAMEDB_CPP_00002), MB_OK);
		return false;
	}

	ToLogService("map", "WinTicket init succeeded. table={}", _get_table());
	return true;
}

bool CTableWinTicket::GetTicket(int issue)
{
	ToLogService("map", "CTableWinTicket::GetTicket requested. issue={}", issue);
	return true;
}

bool CTableWinTicket::AddTicket(int issue, char* itemno, int grade)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTableWinTicket::AddTicket requested. issue={}, has_itemno={}, grade={}", issue, itemno ? 1 : 0, grade);
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE,
		"insert into %s (issue, itemno, grade, createdate) values (?, ?, ?, getdate())",
		_get_table()) < 0)
	{
		ToLogService("map", "SQL sentence length slop over while building WinTicket add insert. issue={}, has_itemno={}, grade={}", issue, itemno ? 1 : 0, grade);
		g_sql[0] = '\0';
		return false;
	}

	std::lock_guard<std::recursive_mutex> dbLock(_db->connection_mutex());
	ScopedSqlStatement stmt(_hdbc);
	SQLHSTMT hstmt = stmt.get();
	SQLRETURN l_sqlret = stmt.AllocResult();
	if (!SQL_SUCCEEDED(l_sqlret))
	{
		handle_err(_hdbc, SQL_HANDLE_DBC, l_sqlret);
		ToLogService("map", "WinTicket add statement allocation failed. issue={}, grade={}, exec_result={}", issue, grade, static_cast<int>(l_sqlret));
		return false;
	}

	bool insertOk = false;
	SQLLEN affectedRows = 0;
	SQLINTEGER issueParam = static_cast<SQLINTEGER>(issue);
	SQLINTEGER gradeParam = static_cast<SQLINTEGER>(grade);
	SQLLEN issueInd = 0;
	SQLLEN itemNoLen = static_cast<SQLLEN>(strlen(itemno ? itemno : ""));
	SQLLEN gradeInd = 0;
	do
	{
		l_sqlret = stmt.SetQueryTimeout();
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, g_sql);
			break;
		}

		l_sqlret = SQLPrepare(hstmt, reinterpret_cast<SQLCHAR*>(g_sql), SQL_NTS);
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, g_sql);
			break;
		}

		l_sqlret = SQLBindParameter(hstmt, 1, SQL_PARAM_INPUT, SQL_C_SLONG, SQL_INTEGER,
			0, 0, &issueParam, 0, &issueInd);
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, g_sql);
			break;
		}

		l_sqlret = SQLBindParameter(hstmt, 2, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_VARCHAR,
			static_cast<SQLULEN>(itemNoLen), 0, const_cast<char*>(itemno ? itemno : ""), static_cast<SQLLEN>(itemNoLen + 1), &itemNoLen);
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, g_sql);
			break;
		}

		l_sqlret = SQLBindParameter(hstmt, 3, SQL_PARAM_INPUT, SQL_C_SLONG, SQL_INTEGER,
			0, 0, &gradeParam, 0, &gradeInd);
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, g_sql);
			break;
		}

		l_sqlret = SQLExecute(hstmt);
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, g_sql);
			break;
		}

		l_sqlret = SQLRowCount(hstmt, &affectedRows);
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, g_sql);
			break;
		}

		insertOk = affectedRows == 1;
	} while (0);

	if (!insertOk)
	{
		ToLogService("map", "WinTicket add failed or affected unexpected row-count. issue={}, grade={}, exec_result={}, affected_rows={}",
			issue, grade, static_cast<int>(l_sqlret), static_cast<long long>(affectedRows));
		return false;
	}

	ToLogService("map", "WinTicket add succeeded. issue={}, grade={}", issue, grade);
	return true;
}

bool CTableWinTicket::Exchange(int issue, char* itemno)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTableWinTicket::Exchange requested. issue={}, has_itemno={}", issue, itemno ? 1 : 0);
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE, "update %s set num = num + 1 where issue = ? and itemno = ?",
		_get_table()) < 0)
	{
		ToLogService("map", "SQL sentence length slop over while building WinTicket exchange update. issue={}, has_itemno={}", issue, itemno ? 1 : 0);
		g_sql[0] = '\0';
		return false;
	}

	if (strlen(g_sql) >= SQL_MAXLEN)
	{
		//FILE	*pf = fopen("log\\SQL.txt", "a+");
		FILE	*pf = fopen("log\\SQLsentence_length_slopover.txt", "a+");
		if (pf)
		{
			fprintf(pf, "%s\n\n", g_sql);
			fclose(pf);
		}
		//LG("enter_map", "SQL!\n");
		ToLogService("map", "WinTicket exchange SQL_MAXLEN overflow. issue={}, sql_length={}", issue, strlen(g_sql));
		return false;
	}
	std::lock_guard<std::recursive_mutex> dbLock(_db->connection_mutex());
	ScopedSqlStatement stmt(_hdbc);
	SQLHSTMT hstmt = stmt.get();
	SQLRETURN l_sqlret = stmt.AllocResult();
	if (!SQL_SUCCEEDED(l_sqlret))
	{
		handle_err(_hdbc, SQL_HANDLE_DBC, l_sqlret);
		ToLogService("map", "WinTicket exchange statement allocation failed. issue={}, exec_result={}", issue, static_cast<int>(l_sqlret));
		return false;
	}

	bool updateOk = false;
	SQLLEN affectedRows = 0;
	SQLINTEGER issueParam = static_cast<SQLINTEGER>(issue);
	SQLLEN issueInd = 0;
	SQLLEN itemNoLen = static_cast<SQLLEN>(strlen(itemno ? itemno : ""));
	do
	{
		l_sqlret = stmt.SetQueryTimeout();
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, g_sql);
			break;
		}

		l_sqlret = SQLPrepare(hstmt, reinterpret_cast<SQLCHAR*>(g_sql), SQL_NTS);
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, g_sql);
			break;
		}

		l_sqlret = SQLBindParameter(hstmt, 1, SQL_PARAM_INPUT, SQL_C_SLONG, SQL_INTEGER,
			0, 0, &issueParam, 0, &issueInd);
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, g_sql);
			break;
		}

		l_sqlret = SQLBindParameter(hstmt, 2, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_VARCHAR,
			static_cast<SQLULEN>(itemNoLen), 0, const_cast<char*>(itemno ? itemno : ""), static_cast<SQLLEN>(itemNoLen + 1), &itemNoLen);
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, g_sql);
			break;
		}

		l_sqlret = SQLExecute(hstmt);
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, g_sql);
			break;
		}

		l_sqlret = SQLRowCount(hstmt, &affectedRows);
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, g_sql);
			break;
		}

		updateOk = affectedRows == 1;
	} while (0);

	if (!updateOk)
	{
		ToLogService("map", "WinTicket exchange failed or affected unexpected row-count. issue={}, exec_result={}, affected_rows={}",
			issue, static_cast<int>(l_sqlret), static_cast<long long>(affectedRows));
		return false;
	}

	ToLogService("map", "WinTicket exchange succeeded. issue={}", issue);
	return true;
}

bool CTableAmphitheaterSetting::Init(void)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTableAmphitheaterSetting::Init requested. table={}", _get_table());
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE, "select season from %s where 1=2", _get_table()) < 0)
	{
		ToLogService("map", "SQL sentence length slop over while building AmphitheaterSetting init probe. table={}", _get_table());
		g_sql[0] = '\0';
		return false;
	}

	short sExec =  exec_sql_direct(g_sql);
	if (!DBOK(sExec))
	{
		//MessageBox(0, "(AmphitheaterSetting)", "", MB_OK);
		char buffer[255];
		if (_snprintf_s(buffer, sizeof(buffer), _TRUNCATE, RES_STRING(GM_GAMEDB_CPP_00001), "AmphitheaterSetting") < 0)
		{
			ToLogService("errors", "error message format overflow: AmphitheaterSetting");
		}
		ToLogService("map", "AmphitheaterSetting init execute failed. table={}, exec_result={}", _get_table(), sExec);
		MessageBox(0, buffer, RES_STRING(GM_GAMEDB_CPP_00002), MB_OK);
		return false;
	}

	ToLogService("map", "AmphitheaterSetting init succeeded. table={}", _get_table());
	return true;
}

// 
bool CTableAmphitheaterSetting::GetCurrentSeason(int& season, int& round)
{
	ToLogService("map", "CTableAmphitheaterSetting::GetCurrentSeason requested.");
	season = -1;
	round = -1;
	string buf[2]; 
	char param[] = "season, [round]";
	char filter[80]; 
	if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "state  =%d", AmphitheaterSetting::enumCURRENT) < 0)
	{
		ToLogService("map", "AmphitheaterSetting current season filter build overflow. state={}", static_cast<int>(AmphitheaterSetting::enumCURRENT));
		return false;
	}

	int r = _get_row(buf, 2, param, filter);
	int	r1 = get_affected_rows();
	if (DBOK(r) && r1 == 1)
	{
		if (!TryParseSqlIntLiteral(buf[0].c_str(), season) || !TryParseSqlIntLiteral(buf[1].c_str(), round))
		{
			ToLogService("map", "AmphitheaterSetting current season rejected malformed value. raw_season={}, raw_round={}", buf[0], buf[1]);
			season = -1;
			round = -1;
			return false;
		}
		ToLogService("map", "AmphitheaterSetting current season resolved. season={}, round={}, affected_rows={}", season, round, r1);
		return true;
	}

	ToLogService("map", "AmphitheaterSetting current season lookup failed. get_row_result={}, affected_rows={}, filter={}", r, r1, filter);
    return false;
}

// 
bool CTableAmphitheaterSetting::AddSeason(int season)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTableAmphitheaterSetting::AddSeason requested. season={}", season);
	//insert into AmphitheaterSetting (section, season, [round], state, createdate, updatetime) values (1, 1, 1, 0, getdate(), getdate())

	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE,
		"insert into %s (section, season, [round], state, createdate, updatetime,winner) values (%d, %d, %d, %d, getdate(), getdate(), NULL)",
		_get_table(), 1, season, 1, AmphitheaterSetting::enumCURRENT) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "AmphitheaterSetting add season SQL build overflow. season={}, round={}, state={}", season, 1, static_cast<int>(AmphitheaterSetting::enumCURRENT));
		return false;
	}

	short sExec = exec_sql_direct( g_sql );
	if (!DBOK(sExec))
	{
		ToLogService("map", "AmphitheaterSetting add season execute failed. season={}, round={}, state={}, exec_result={}", season, 1, static_cast<int>(AmphitheaterSetting::enumCURRENT), sExec);
		return false;
	}
	if (DBNODATA(sExec))
	{
		ToLogService("map", "AmphitheaterSetting add season returned DBNODATA. season={}, round={}, state={}", season, 1, static_cast<int>(AmphitheaterSetting::enumCURRENT));
		return false;
	}
	if (get_affected_rows() != 1)
	{
		ToLogService("map", "AmphitheaterSetting add season affected unexpected row-count. season={}, round={}, state={}, affected_rows={}", season, 1, static_cast<int>(AmphitheaterSetting::enumCURRENT), get_affected_rows());
		return false;
	}

	ToLogService("map", "AmphitheaterSetting add season succeeded. season={}, round={}, state={}", season, 1, static_cast<int>(AmphitheaterSetting::enumCURRENT));
	return true;
}

// 
bool CTableAmphitheaterSetting::DisuseSeason(int season, int state,const char* winner)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTableAmphitheaterSetting::DisuseSeason requested. season={}, state={}, has_winner={}", season, state, winner ? 1 : 0);
	const char* winnerLiteral = "NULL";
	char winnerBuffer[32] = { 0 };
	if (winner && winner[0] != '\0')
	{
		if (_stricmp(winner, "NULL") == 0)
		{
			winnerLiteral = "NULL";
		}
		else
		{
			int winnerId = 0;
			if (!TryParseSqlIntLiteral(winner, winnerId))
			{
				ToLogService("common", "amphitheater invalid winner literal: {}", winner);
				return false;
			}

			if (_snprintf_s(winnerBuffer, sizeof(winnerBuffer), _TRUNCATE, "%d", winnerId) < 0)
			{
				ToLogService("map", "AmphitheaterSetting disuse season winner format overflow. season={}, state={}, winner_id={}", season, state, winnerId);
				return false;
			}
			winnerLiteral = winnerBuffer;
		}
	}

	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE,
		"update %s set state = %d, updatetime = getdate(),winner = %s where season = %d",
		_get_table(), state, winnerLiteral, season) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "AmphitheaterSetting disuse season SQL build overflow. season={}, state={}, winner={}", season, state, winnerLiteral);
		return false;
	}

	short sExec = exec_sql_direct( g_sql );

	if (!DBOK(sExec))
	{
		ToLogService("map", "AmphitheaterSetting disuse season execute failed. season={}, state={}, winner={}, exec_result={}", season, state, winnerLiteral, sExec);
		return false;
	}
	if (DBNODATA(sExec))
	{
		ToLogService("map", "AmphitheaterSetting disuse season returned DBNODATA. season={}, state={}, winner={}", season, state, winnerLiteral);
		return false;
	}
	if (get_affected_rows() != 1)
	{
		ToLogService("map", "AmphitheaterSetting disuse season affected unexpected row-count. season={}, state={}, winner={}, affected_rows={}", season, state, winnerLiteral, get_affected_rows());
		return false;
	}

	ToLogService("map", "AmphitheaterSetting disuse season succeeded. season={}, state={}, winner={}", season, state, winnerLiteral);
	return true;
}

// 
bool CTableAmphitheaterSetting::UpdateRound(int season, int round)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTableAmphitheaterSetting::UpdateRound requested. season={}, round={}", season, round);
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE,
		"update %s set [round] = %d, updatetime = getdate() where season = %d",
		_get_table(), round, season) < 0)
	{
		ToLogService("map", "AmphitheaterSetting update round SQL build overflow. season={}, round={}", season, round);
		g_sql[0] = '\0';
		return false;
	}

	short sExec = exec_sql_direct( g_sql );

	if (!DBOK(sExec))
	{
		ToLogService("map", "AmphitheaterSetting update round execute failed. season={}, round={}, exec_result={}", season, round, sExec);
		return false;
	}
	if (DBNODATA(sExec))
	{
		ToLogService("map", "AmphitheaterSetting update round returned DBNODATA. season={}, round={}", season, round);
		return false;
	}
	if (get_affected_rows() != 1)
	{
		ToLogService("map", "AmphitheaterSetting update round affected unexpected row-count. season={}, round={}, affected_rows={}", season, round, get_affected_rows());
		return false;
	}

	ToLogService("map", "AmphitheaterSetting update round succeeded. season={}, round={}", season, round);
	return true;
}

bool CTableAmphitheaterTeam::Init(void)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTableAmphitheaterTeam::Init requested. table={}", _get_table());
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE, "select id from %s where 1=2", _get_table()) < 0)
	{
		ToLogService("map", "AmphitheaterTeam init SQL build overflow. table={}", _get_table());
		g_sql[0] = '\0';
		return false;
	}

	short sExec =  exec_sql_direct(g_sql);
	if (!DBOK(sExec))
	{
		//MessageBox(0, "(AmphitheaterTeam)", "", MB_OK);
		char buffer[255];
		if (_snprintf_s(buffer, sizeof(buffer), _TRUNCATE, RES_STRING(GM_GAMEDB_CPP_00001), "AmphitheaterTeam") < 0)
		{
			ToLogService("errors", "error message format overflow: AmphitheaterTeam");
		}
		ToLogService("map", "AmphitheaterTeam init execute failed. table={}, exec_result={}", _get_table(), sExec);
		MessageBox(0, buffer, RES_STRING(GM_GAMEDB_CPP_00002), MB_OK);
		return false;
	}

	ToLogService("map", "AmphitheaterTeam init succeeded. table={}", _get_table());
	return true;
}

//  
bool CTableAmphitheaterTeam::GetTeamCount(int& count)
{
	ToLogService("map", "CTableAmphitheaterTeam::GetTeamCount requested.");
	count = -1;
	string buf[1]; 
	char param[] = "count(*)";
	char filter[80]; 
	if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "state > %d", AmphitheaterTeam::enumNotUse) < 0)
	{
		ToLogService("map", "AmphitheaterTeam get count filter build overflow. state_threshold={}", static_cast<int>(AmphitheaterTeam::enumNotUse));
		return false;
	}

	int r = _get_row(buf, 1, param, filter);
	int	r1 = get_affected_rows();
	if (DBOK(r) && r1 > 0)
	{
		count = Str2Int(buf[0]);
		ToLogService("map", "AmphitheaterTeam get count resolved. count={}, affected_rows={}", count, r1);
		return true;
	}
	ToLogService("map", "AmphitheaterTeam get count lookup failed. get_row_result={}, affected_rows={}, filter={}", r, r1, filter);
    return false;
}

// 
bool CTableAmphitheaterTeam::GetNoUseTeamID(int &teamID)
{
	ToLogService("map", "CTableAmphitheaterTeam::GetNoUseTeamID requested.");
	// ID
	teamID = 0;
	string buf[1]; 
	char param[] = "top(1) id";
	char filter[80]; 
	if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "state = %d", AmphitheaterTeam::enumNotUse) < 0)
	{
		ToLogService("map", "AmphitheaterTeam get no-use team filter build overflow. state={}", static_cast<int>(AmphitheaterTeam::enumNotUse));
		return false;
	}

	int r = _get_row(buf, 1, param, filter);
	int	r1 = get_affected_rows();
	if ( DBOK(r) && r1 > 0)
	{
		teamID = Str2Int(buf[0]);
		ToLogService("map", "AmphitheaterTeam get no-use team resolved. team_id={}, affected_rows={}", teamID, r1);
		return true;
	}

	ToLogService("map", "AmphitheaterTeam get no-use team lookup failed. get_row_result={}, affected_rows={}, filter={}", r, r1, filter);
	return false;
}

//  teamID
bool CTableAmphitheaterTeam::TeamSignUP(int &teamID, int captain, int member1, int member2)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTableAmphitheaterTeam::TeamSignUP requested. captain={}, member1={}, member2={}", captain, member1, member2);
	// ID
	if(teamID < 0)
	{
		if(!GetNoUseTeamID(teamID))
			return false;
	}

	char member[50];
	if (_snprintf_s(member, sizeof(member), _TRUNCATE, "%d,%d", member1, member2) < 0)
	{
		ToLogService("map", "AmphitheaterTeam sign-up member format overflow. team_id={}, captain={}, member1={}, member2={}", teamID, captain, member1, member2);
		return false;
	}

	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE,
		"update %s set captain = %d, member = '%s', state = %d, updatetime = getdate() where id = %d and state = %d",
		_get_table(), captain, member, AmphitheaterTeam::enumUse, teamID, AmphitheaterTeam::enumNotUse) < 0)
	{
		ToLogService("map", "AmphitheaterTeam sign-up SQL build overflow. team_id={}, captain={}, member={}, state={}", teamID, captain, member, static_cast<int>(AmphitheaterTeam::enumUse));
		g_sql[0] = '\0';
		return false;
	}

	short sExec = exec_sql_direct( g_sql );

	if (!DBOK(sExec))
	{
		ToLogService("map", "AmphitheaterTeam sign-up execute failed. team_id={}, captain={}, member={}, state={}, exec_result={}", teamID, captain, member, static_cast<int>(AmphitheaterTeam::enumUse), sExec);
		return false;
	}
	if (DBNODATA(sExec))
	{
		ToLogService("map", "AmphitheaterTeam sign-up returned DBNODATA. team_id={}, captain={}, member={}, state={}", teamID, captain, member, static_cast<int>(AmphitheaterTeam::enumUse));
		return false;
	}
	if (get_affected_rows() != 1)
	{
		ToLogService("map", "AmphitheaterTeam sign-up affected unexpected row-count. team_id={}, captain={}, member={}, state={}, affected_rows={}", teamID, captain, member, static_cast<int>(AmphitheaterTeam::enumUse), get_affected_rows());
		return false;
	}

	ToLogService("map", "AmphitheaterTeam sign-up succeeded. team_id={}, captain={}, member={}, state={}", teamID, captain, member, static_cast<int>(AmphitheaterTeam::enumUse));
	return true;
}

// 
bool CTableAmphitheaterTeam::TeamCancel(int teamID)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTableAmphitheaterTeam::TeamCancel requested. team_id={}", teamID);
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE,
		"update %s set captain = null, member = null, matchno = 0, state = %d, updatetime = getdate() where id = %d",
		_get_table(), AmphitheaterTeam::enumNotUse, teamID) < 0)
	{
		ToLogService("map", "AmphitheaterTeam cancel SQL build overflow. team_id={}, state={}", teamID, static_cast<int>(AmphitheaterTeam::enumNotUse));
		g_sql[0] = '\0';
		return false;
	}

	short sExec = exec_sql_direct( g_sql );

	if (!DBOK(sExec))
	{
		ToLogService("map", "AmphitheaterTeam cancel execute failed. team_id={}, state={}, exec_result={}", teamID, static_cast<int>(AmphitheaterTeam::enumNotUse), sExec);
		return false;
	}
	if (DBNODATA(sExec))
	{
		ToLogService("map", "AmphitheaterTeam cancel returned DBNODATA. team_id={}, state={}", teamID, static_cast<int>(AmphitheaterTeam::enumNotUse));
		return false;
	}
	if (get_affected_rows() != 1)
	{
		ToLogService("map", "AmphitheaterTeam cancel affected unexpected row-count. team_id={}, state={}, affected_rows={}", teamID, static_cast<int>(AmphitheaterTeam::enumNotUse), get_affected_rows());
		return false;
	}

	ToLogService("map", "AmphitheaterTeam cancel succeeded. team_id={}, state={}", teamID, static_cast<int>(AmphitheaterTeam::enumNotUse));
	return true;
}

// 
bool CTableAmphitheaterTeam::TeamUpdate(int teamID, int matchNo, int state, int winnum, int losenum, int relivenum)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTableAmphitheaterTeam::TeamUpdate requested. team_id={}, match_no={}, state={}, win_num={}, lose_num={}, relive_num={}", teamID, matchNo, state, winnum, losenum, relivenum);

	if (teamID <= 0 || matchNo < 0 || state < AmphitheaterTeam::enumNotUse || state > AmphitheaterTeam::enumOut ||
		winnum < 0 || losenum < 0 || relivenum < 0)
	{
		ToLogService("map", "AmphitheaterTeam update rejected invalid arguments. team_id={}, match_no={}, state={}, win_num={}, lose_num={}, relive_num={}",
			teamID, matchNo, state, winnum, losenum, relivenum);
		return false;
	}

	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE,
		"update %s set matchno = %d, state = %d, winnum = %d, losenum = %d, relivenum = %d, updatetime = getdate() where id = %d",
		_get_table(), matchNo, state, winnum, losenum, relivenum, teamID) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "AmphitheaterTeam update SQL build overflow. team_id={}, match_no={}, state={}", teamID, matchNo, state);
		return false;
	}

	short sExec = exec_sql_direct(g_sql);
	if (!DBOK(sExec))
	{
		ToLogService("map", "AmphitheaterTeam update execute failed. team_id={}, match_no={}, state={}, exec_result={}", teamID, matchNo, state, sExec);
		return false;
	}
	if (DBNODATA(sExec))
	{
		ToLogService("map", "AmphitheaterTeam update returned DBNODATA. team_id={}, match_no={}, state={}", teamID, matchNo, state);
		return false;
	}
	if (get_affected_rows() != 1)
	{
		ToLogService("map", "AmphitheaterTeam update affected unexpected row-count. team_id={}, match_no={}, state={}, affected_rows={}",
			teamID, matchNo, state, get_affected_rows());
		return false;
	}

	ToLogService("map", "AmphitheaterTeam update succeeded. team_id={}, match_no={}, state={}, win_num={}, lose_num={}, relive_num={}",
		teamID, matchNo, state, winnum, losenum, relivenum);
	return true;
}

// 
bool CTableAmphitheaterTeam::IsValidAmphitheaterTeam(int teamID, int captainID, int member1, int member2)
{
	ToLogService("map", "CTableAmphitheaterTeam::IsValidAmphitheaterTeam requested. team_id={}, captain_id={}, member1={}, member2={}", teamID, captainID, member1, member2);
	string buf[1]; 
	char param[] = "count(*)";
	char filter[80]; 
	int HasValid = 0;
	if (_snprintf_s(filter, sizeof(filter), _TRUNCATE,
		"id = %d and captain = %d and (member = '%d,%d' or member = '%d,%d')",
		teamID, captainID, member1, member2, member2, member1) < 0)
	{
		ToLogService("map", "AmphitheaterTeam validity filter build overflow. team_id={}, captain_id={}, member1={}, member2={}", teamID, captainID, member1, member2);
		return false;
	}

	int r = _get_row(buf, 1, param, filter);
	int	r1 = get_affected_rows();
	if ( DBOK(r) && r1 > 0)
	{
		HasValid = Str2Int(buf[0]);
		ToLogService("map", "AmphitheaterTeam validity resolved. team_id={}, captain_id={}, member1={}, member2={}, count={}, affected_rows={}", teamID, captainID, member1, member2, HasValid, r1);
		if ( HasValid>0)
			return true;
		else
			return false;
	}

	ToLogService("map", "AmphitheaterTeam validity lookup failed. team_id={}, captain_id={}, member1={}, member2={}, get_row_result={}, affected_rows={}, filter={}", teamID, captainID, member1, member2, r, r1, filter);
	return false;
}
//Add by sunny.sun20080714
//
bool CTableAmphitheaterTeam::IsLogin(int pActorID)
{
	ToLogService("map", "CTableAmphitheaterTeam::IsLogin requested. actor_id={}", pActorID);
	string buf[1];
	char param[] = "count(*)";
	char filter[80];
	int PActorIDNum = 0;

	if (_snprintf_s(filter, sizeof(filter), _TRUNCATE,
		"captain = %d or member like '%d,%' or member like '%,%d'", pActorID, pActorID, pActorID) < 0)
	{
		ToLogService("map", "AmphitheaterTeam is-login filter build overflow. actor_id={}", pActorID);
		return false;
	}

	int r = _get_row(buf, 1, param, filter);
	int	r1 = get_affected_rows();
	if ( DBOK(r) && r1 > 0)
	{
		PActorIDNum = Str2Int(buf[0]);
		ToLogService("map", "AmphitheaterTeam is-login resolved. actor_id={}, count={}, affected_rows={}", pActorID, PActorIDNum, r1);
		return PActorIDNum > 0;
	}
	ToLogService("map", "AmphitheaterTeam is-login lookup failed. actor_id={}, get_row_result={}, affected_rows={}, filter={}", pActorID, r, r1, filter);
	return false;
}

//
bool CTableAmphitheaterTeam::IsMapFull(int MapID,int & PActorIDNum)
{
	ToLogService("map", "CTableAmphitheaterTeam::IsMapFull requested. map_id={}", MapID);
	string buf[1];
	char param[] = "count(*)";
	char filter[80];
	PActorIDNum = -1;
	
	if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "map = %d ", MapID) < 0)
	{
		ToLogService("map", "AmphitheaterTeam is-map-full filter build overflow. map_id={}", MapID);
		return false;
	}

	int r = _get_row(buf, 1, param, filter);
	int	r1 = get_affected_rows();

	if ( DBOK(r) && r1 > 0)
	{
		PActorIDNum = Str2Int(buf[0]);
		ToLogService("map", "AmphitheaterTeam is-map-full resolved. map_id={}, actor_count={}, affected_rows={}", MapID, PActorIDNum, r1);
		return PActorIDNum > 2;
	}
	ToLogService("map", "AmphitheaterTeam is-map-full lookup failed. map_id={}, get_row_result={}, affected_rows={}, filter={}", MapID, r, r1, filter);
	return false;
}
//mapflag
bool CTableAmphitheaterTeam::UpdateMapNum(int Teamid,int Mapid,int MapFlag)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTableAmphitheaterTeam::UpdateMapNum requested. team_id={}, map_id={}, map_flag={}", Teamid, Mapid, MapFlag);
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE,
		"update %s set mapflag = %d where id = %d and map = %d", _get_table(), MapFlag, Teamid, Mapid) < 0)
	{
		ToLogService("map", "AmphitheaterTeam update map-num SQL build overflow. team_id={}, map_id={}, map_flag={}", Teamid, Mapid, MapFlag);
		g_sql[0] = '\0';
		return false;
	}

	short sExec = exec_sql_direct( g_sql );

	if (!DBOK(sExec))
	{
		ToLogService("map", "AmphitheaterTeam update map-num execute failed. team_id={}, map_id={}, map_flag={}, exec_result={}", Teamid, Mapid, MapFlag, sExec);
		return false;
	}
	if (DBNODATA(sExec))
	{
		ToLogService("map", "AmphitheaterTeam update map-num returned DBNODATA. team_id={}, map_id={}, map_flag={}", Teamid, Mapid, MapFlag);
		return false;
	}
	if (get_affected_rows() != 1)
	{
		ToLogService("map", "AmphitheaterTeam update map-num affected unexpected row-count. team_id={}, map_id={}, map_flag={}, affected_rows={}", Teamid, Mapid, MapFlag, get_affected_rows());
		return false;
	}

	ToLogService("map", "AmphitheaterTeam update map-num succeeded. team_id={}, map_id={}, map_flag={}", Teamid, Mapid, MapFlag);
	return true;
}

//mapflag
bool CTableAmphitheaterTeam::GetMapFlag(int Teamid,int & Mapflag)
{
	ToLogService("map", "CTableAmphitheaterTeam::GetMapFlag requested. team_id={}", Teamid);
	string buf[1];
	char param[] = "mapflag";
	char filter[80];
	
	if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "id = %d ", Teamid) < 0)
	{
		ToLogService("map", "AmphitheaterTeam get map-flag filter build overflow. team_id={}", Teamid);
		return false;
	}

	int r = _get_row(buf, 1, param, filter);
	int	r1 = get_affected_rows();

	if ( DBOK(r) && r1 > 0)
	{
		Mapflag = Str2Int(buf[0]);
		ToLogService("map", "AmphitheaterTeam get map-flag resolved. team_id={}, map_flag={}, affected_rows={}", Teamid, Mapflag, r1);
		return true;
	}
	ToLogService("map", "AmphitheaterTeam get map-flag lookup failed. team_id={}, get_row_result={}, affected_rows={}, filter={}", Teamid, r, r1, filter);
	return false;
}

//,state = 1 state= 3
bool CTableAmphitheaterTeam::SetMaxBallotTeamRelive(void)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTableAmphitheaterTeam::SetMaxBallotTeamRelive requested.");
	string buf[1];
	char param[] = "count(*)";
	char filter[80];
	int state = 0;
	int OddOrEven = 0;

	if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "state = %d", AmphitheaterTeam::enumPromotion) < 0)
	{
		ToLogService("map", "AmphitheaterTeam set max-ballot relive promotion filter build overflow. state={}", static_cast<int>(AmphitheaterTeam::enumPromotion));
		return false;
	}
	int r = _get_row(buf, 1, param, filter);
	if ( DBOK(r))
	{
		state = Str2Int(buf[0]);
		if ( state%2 == 0 )
			OddOrEven = 2;
		else
			OddOrEven = 1;
	}
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE,
		"update %s set state = %d ,relivenum = 0 where id in (select top %d id from %s where state = %d  order by relivenum desc)",
		_get_table(), AmphitheaterTeam::enumPromotion, OddOrEven, _get_table(), AmphitheaterTeam::enumRelive) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "AmphitheaterTeam set max-ballot relive first SQL build overflow. top_count={}, promotion_state={}, relive_state={}", OddOrEven, static_cast<int>(AmphitheaterTeam::enumPromotion), static_cast<int>(AmphitheaterTeam::enumRelive));
		return false;
	}
	if (!begin_tran())
	{
		ToLogService("map", "AmphitheaterTeam set max-ballot relive failed: begin_tran rejected. top_count={}", OddOrEven);
		return false;
	}
	short sExec1 = exec_sql_direct( g_sql );
	if (!DBOK(sExec1))
	{
		g_sql[0] = '\0';
		ToLogService("map", "AmphitheaterTeam set max-ballot relive first execute failed. top_count={}, promotion_state={}, relive_state={}, exec_result={}", OddOrEven, static_cast<int>(AmphitheaterTeam::enumPromotion), static_cast<int>(AmphitheaterTeam::enumRelive), sExec1);
		this->rollback();
		return false;
	}

	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE,
		"update %s set state = %d ,relivenum = 0 where state = %d or state = %d",
		_get_table(), AmphitheaterTeam::enumOut, AmphitheaterTeam::enumRelive, AmphitheaterTeam::enumUse) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "AmphitheaterTeam set max-ballot relive second SQL build overflow. out_state={}, relive_state={}, use_state={}", static_cast<int>(AmphitheaterTeam::enumOut), static_cast<int>(AmphitheaterTeam::enumRelive), static_cast<int>(AmphitheaterTeam::enumUse));
		this->rollback();
		return false;
	}
	short sExec2 = exec_sql_direct( g_sql );

	if (!DBOK(sExec2))
	{
		ToLogService("map", "AmphitheaterTeam set max-ballot relive execute failed. first_exec_result={}, second_exec_result={}", sExec1, sExec2);
		this->rollback();
		return false;
	}
	if (!commit_tran())
	{
		ToLogService("map", "AmphitheaterTeam set max-ballot relive failed: commit_tran rejected. first_exec_result={}, second_exec_result={}", sExec1, sExec2);
		this->rollback();
		return false;
	}
	ToLogService("map", "AmphitheaterTeam set max-ballot relive succeeded. top_count={}, first_exec_result={}, second_exec_result={}", OddOrEven, sExec1, sExec2);
	return true;
}

//
bool CTableAmphitheaterTeam::SetMatchResult(int Teamid1,int Teamid2,int Id1state,int Id2state)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTableAmphitheaterTeam::SetMatchResult requested. team1_id={}, team2_id={}, state1={}, state2={}", Teamid1, Teamid2, Id1state, Id2state);
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE, "update %s set state = %d where id = %d",
		_get_table(), Id1state, Teamid1) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "AmphitheaterTeam set match result first SQL build overflow. team_id={}, state={}", Teamid1, Id1state);
		return false;
	}
	if (!begin_tran())
	{
		ToLogService("map", "AmphitheaterTeam set match result failed: begin_tran rejected. team1_id={}, team2_id={}", Teamid1, Teamid2);
		return false;
	}
	short sExec1 = exec_sql_direct( g_sql );
	int rows1 = get_affected_rows();
	if (!DBOK(sExec1))
	{
		g_sql[0] = '\0';
		ToLogService("map", "AmphitheaterTeam set match result first execute failed. team_id={}, state={}, exec_result={}", Teamid1, Id1state, sExec1);
		this->rollback();
		return false;
	}
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE, "update %s set state = %d where id = %d",
		_get_table(), Id2state, Teamid2) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "AmphitheaterTeam set match result second SQL build overflow. team_id={}, state={}", Teamid2, Id2state);
		this->rollback();
		return false;
	}
	short sExec2 = exec_sql_direct( g_sql );
	int rows2 = get_affected_rows();

	if (!DBOK(sExec2))
	{
		ToLogService("map", "AmphitheaterTeam set match result execute failed. team1_id={}, team2_id={}, first_exec_result={}, second_exec_result={}", Teamid1, Teamid2, sExec1, sExec2);
		this->rollback();
		return false;
	}
	if (DBNODATA(sExec1)||DBNODATA(sExec2))
	{
		ToLogService("map", "AmphitheaterTeam set match result returned DBNODATA. team1_id={}, team2_id={}, first_exec_result={}, second_exec_result={}", Teamid1, Teamid2, sExec1, sExec2);
		this->rollback();
		return false;
	}
	if (rows1 != 1 || rows2 != 1)
	{
		ToLogService("map", "AmphitheaterTeam set match result affected unexpected row-count. team1_id={}, team2_id={}, rows1={}, rows2={}", Teamid1, Teamid2, rows1, rows2);
		this->rollback();
		return false;
	}
	if (!commit_tran())
	{
		ToLogService("map", "AmphitheaterTeam set match result failed: commit_tran rejected. team1_id={}, team2_id={}, rows1={}, rows2={}", Teamid1, Teamid2, rows1, rows2);
		this->rollback();
		return false;
	}
	ToLogService("map", "AmphitheaterTeam set match result succeeded. team1_id={}, team2_id={}, rows1={}, rows2={}", Teamid1, Teamid2, rows1, rows2);
	return true;
}
//mapid id
bool CTableAmphitheaterTeam::GetCaptainByMapId(int Mapid,string &Captainid1,string &Captainid2)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTableAmphitheaterTeam::GetCaptainByMapId requested. map_id={}", Mapid);
	string NoCaptain = "";
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE, "select captain from %s where map = %d", _get_table(), Mapid) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "AmphitheaterTeam get captain-by-map SQL build overflow. map_id={}", Mapid);
		return false;
	}
	vector< vector< string > > data;

	getalldata(g_sql, data);

	int MapCaptainNum = (int)data.size();
	if( MapCaptainNum > 2 || MapCaptainNum == 0)
	{
		ToLogService("map", "AmphitheaterTeam get captain-by-map invalid result count. map_id={}, captain_count={}", Mapid, MapCaptainNum);
		return false;
	}
	if( MapCaptainNum < 2)
	{	

		Captainid1 = data[0][0];
		Captainid2 = NoCaptain;
		ToLogService("map", "AmphitheaterTeam get captain-by-map resolved single captain. map_id={}, captain1={}", Mapid, Captainid1);
		return true;
	}
	else
	{
		Captainid1 = data[0][0];
		Captainid2 = data[1][0];
		ToLogService("map", "AmphitheaterTeam get captain-by-map resolved pair. map_id={}, captain1={}, captain2={}", Mapid, Captainid1, Captainid2);
		return true;
	}
	return false;
}
//map
bool CTableAmphitheaterTeam::UpdateMap(int Mapid)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTableAmphitheaterTeam::UpdateMap requested. map_id={}", Mapid);
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE, "update %s set map = null where map = %d  ", _get_table(), Mapid) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "AmphitheaterTeam update map SQL build overflow. map_id={}", Mapid);
		return false;
	}
	short sExec = exec_sql_direct( g_sql );
	
	if (!DBOK(sExec))
	{
		ToLogService("map", "AmphitheaterTeam update map execute failed. map_id={}, exec_result={}", Mapid, sExec);
		return false;
	}
	if (DBNODATA(sExec))
	{
		ToLogService("map", "AmphitheaterTeam update map matched no rows. map_id={}", Mapid);
		return true;
	}
	if (get_affected_rows() < 0)
	{
		ToLogService("map", "AmphitheaterTeam update map affected unexpected row-count. map_id={}, affected_rows={}", Mapid, get_affected_rows());
		return false;
	}
	ToLogService("map", "AmphitheaterTeam update map succeeded. map_id={}, affected_rows={}", Mapid, get_affected_rows());
	return true;
}
//
bool CTableAmphitheaterTeam::GetPromotionAndReliveTeam(vector< vector< string > > &dataPromotion, vector< vector< string > > &dataRelive)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTableAmphitheaterTeam::GetPromotionAndReliveTeam requested.");
	// select A.id, A.captain, A.relivenum, B.atorNome from AmphitheaterTeam A,  character B where B.atorID = A.captain
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE,
		"select B.atorNome,A.id,A.winnum from AmphitheaterTeam A, character B where B.atorID = A.captain and a.state = %d  order by A.winnum DESC",
		AmphitheaterTeam::enumPromotion) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "AmphitheaterTeam get promotion teams SQL build overflow. state={}", static_cast<int>(AmphitheaterTeam::enumPromotion));
		return false;
	}


	if(!getalldata(g_sql, dataPromotion))
	{
		ToLogService("map", "AmphitheaterTeam get promotion teams query failed. state={}", static_cast<int>(AmphitheaterTeam::enumPromotion));
		return false;
	}

	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE,
		"select B.atorNome, A.relivenum ,A.id from AmphitheaterTeam A,  character B where B.atorID = A.captain and A.state = %d  order by A.relivenum DESC",
		AmphitheaterTeam::enumRelive) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "AmphitheaterTeam get relive teams SQL build overflow. state={}", static_cast<int>(AmphitheaterTeam::enumRelive));
		return false;
	}

	if(!getalldata(g_sql, dataRelive))
	{
		ToLogService("map", "AmphitheaterTeam get relive teams query failed. state={}", static_cast<int>(AmphitheaterTeam::enumRelive));
		return false;
	}

	ToLogService("map", "AmphitheaterTeam get promotion and relive teams succeeded. promotion_count={}, relive_count={}", static_cast<int>(dataPromotion.size()), static_cast<int>(dataRelive.size()));
	return true;
}

//
bool CTableAmphitheaterTeam::UpdatReliveNum( int ReID )
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTableAmphitheaterTeam::UpdatReliveNum requested. team_id={}", ReID);
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE, "update %s set relivenum = relivenum + 1 where id = %d ",
		_get_table(), ReID) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "AmphitheaterTeam update relive number SQL build overflow. team_id={}", ReID);
		return false;
	}
	short sExec =  exec_sql_direct(g_sql);
	if(!DBOK(sExec))
	{
		ToLogService("map", "AmphitheaterTeam update relive number execute failed. team_id={}, exec_result={}", ReID, sExec);
		return false;
	}
	if (get_affected_rows() != 1)
	{
		ToLogService("map", "AmphitheaterTeam update relive number affected unexpected row-count. team_id={}, affected_rows={}", ReID, get_affected_rows());
		return false;
	}
	ToLogService("map", "AmphitheaterTeam update relive number succeeded. team_id={}", ReID);
	return true;
}

//
bool CTableAmphitheaterTeam::UpdateAbsentTeamRelive()
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTableAmphitheaterTeam::UpdateAbsentTeamRelive requested.");
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE, "update %s set state = %d where state = %d ",
		_get_table(), AmphitheaterTeam::enumRelive, AmphitheaterTeam::enumUse) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "AmphitheaterTeam update absent-team relive SQL build overflow. target_state={}, source_state={}", static_cast<int>(AmphitheaterTeam::enumRelive), static_cast<int>(AmphitheaterTeam::enumUse));
		return false;
	}
	short sExec = exec_sql_direct( g_sql );
	
	if (!DBOK(sExec))
	{
		ToLogService("map", "AmphitheaterTeam update absent-team relive execute failed. target_state={}, source_state={}, exec_result={}", static_cast<int>(AmphitheaterTeam::enumRelive), static_cast<int>(AmphitheaterTeam::enumUse), sExec);
		return false;
	}
	if (DBNODATA(sExec))
	{
		ToLogService("map", "AmphitheaterTeam update absent-team relive matched no rows. target_state={}, source_state={}", static_cast<int>(AmphitheaterTeam::enumRelive), static_cast<int>(AmphitheaterTeam::enumUse));
		return true;
	}
	if (get_affected_rows() < 0)
	{
		ToLogService("map", "AmphitheaterTeam update absent-team relive affected unexpected row-count. affected_rows={}", get_affected_rows());
		return false;
	}
	ToLogService("map", "AmphitheaterTeam update absent-team relive succeeded. affected_rows={}", get_affected_rows());
	return true;
}
//map
bool CTableAmphitheaterTeam::UpdateMapAfterEnter(int CaptainID,int MapID)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTableAmphitheaterTeam::UpdateMapAfterEnter requested. captain_id={}, map_id={}", CaptainID, MapID);
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE, "update %s set map = %d where captain = %d ",
		_get_table(), MapID, CaptainID) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "AmphitheaterTeam update map-after-enter SQL build overflow. captain_id={}, map_id={}", CaptainID, MapID);
		return false;
	}
	short sExec = exec_sql_direct( g_sql );
	if (!DBOK(sExec))
	{
		ToLogService("map", "AmphitheaterTeam update map-after-enter execute failed. captain_id={}, map_id={}, exec_result={}", CaptainID, MapID, sExec);
		return false;
	}
	if (DBNODATA(sExec))
	{
		ToLogService("map", "AmphitheaterTeam update map-after-enter returned DBNODATA. captain_id={}, map_id={}", CaptainID, MapID);
		return false;
	}
	if (get_affected_rows() != 1)
	{
		ToLogService("map", "AmphitheaterTeam update map-after-enter affected unexpected row-count. captain_id={}, map_id={}, affected_rows={}", CaptainID, MapID, get_affected_rows());
		return false;
	}
	ToLogService("map", "AmphitheaterTeam update map-after-enter succeeded. captain_id={}, map_id={}", CaptainID, MapID);
	return true;
}

//Add by sunny.sun20080806
//winnum1
bool CTableAmphitheaterTeam::UpdateWinnum( int teamid )
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTableAmphitheaterTeam::UpdateWinnum requested. team_id={}", teamid);
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE, "update %s set winnum = winnum+1 where id = %d ",
		_get_table(), teamid) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "AmphitheaterTeam update win number SQL build overflow. team_id={}", teamid);
		return false;
	}
	short sExec = exec_sql_direct( g_sql );
	if (!DBOK(sExec))
	{
		ToLogService("map", "AmphitheaterTeam update win number execute failed. team_id={}, exec_result={}", teamid, sExec);
		return false;
	}
	if (DBNODATA(sExec))
	{
		ToLogService("map", "AmphitheaterTeam update win number returned DBNODATA. team_id={}", teamid);
		return false;
	}
	if (get_affected_rows() != 1)
	{
		ToLogService("map", "AmphitheaterTeam update win number affected unexpected row-count. team_id={}, affected_rows={}", teamid, get_affected_rows());
		return false;
	}
	ToLogService("map", "AmphitheaterTeam update win number succeeded. team_id={}", teamid);
	return true;
}
//winnumid
bool CTableAmphitheaterTeam::GetUniqueMaxWinnum( int &teamid )
{
	ToLogService("map", "CTableAmphitheaterTeam::GetUniqueMaxWinnum requested.");
	//select id from AmphitheaterTeam where winnum in (select  max(winnum) from AmphitheaterTeam)
	string buf[1];
	char param[] = "id";
	char filter[80];
	
	if (strcpy_s(filter, sizeof(filter), "winnum in (select  max(winnum) from AmphitheaterTeam)") != 0)
	{
		ToLogService("map", "AmphitheaterTeam get unique max win number filter copy failed.");
		return false;
	}
	int r = _get_row(buf, 1, param, filter);
	int	r1 = get_affected_rows();
	if ( DBOK(r) && r1 > 0)
	{
		if( r1 == 1 )
		{
			teamid = Str2Int(buf[0]);
			ToLogService("map", "AmphitheaterTeam get unique max win number succeeded. team_id={}", teamid);
			return true;
		}
		else
		{
			ToLogService("map", "AmphitheaterTeam get unique max win number returned non-unique result. affected_rows={}", r1);
			return false;
		}
	}
	ToLogService("map", "AmphitheaterTeam get unique max win number lookup failed. get_row_result={}, affected_rows={}", r, r1);
	return false;
}

bool CTableAmphitheaterTeam::SetMatchnoState( int teamid )
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTableAmphitheaterTeam::SetMatchnoState requested. team_id={}", teamid);
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE, "update %s set matchno = 1 where id = %d ",
		_get_table(), teamid) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "AmphitheaterTeam set matchno state SQL build overflow. team_id={}", teamid);
		return false;
	}
	short sExec = exec_sql_direct( g_sql );
	if (!DBOK(sExec))
	{
		ToLogService("map", "AmphitheaterTeam set matchno state execute failed. team_id={}, exec_result={}", teamid, sExec);
		return false;
	}
	if (DBNODATA(sExec))
	{
		ToLogService("map", "AmphitheaterTeam set matchno state returned DBNODATA. team_id={}", teamid);
		return false;
	}
	if (get_affected_rows() != 1)
	{
		ToLogService("map", "AmphitheaterTeam set matchno state affected unexpected row-count. team_id={}, affected_rows={}", teamid, get_affected_rows());
		return false;
	}
	ToLogService("map", "AmphitheaterTeam set matchno state succeeded. team_id={}", teamid);
	return true;
}

bool CTableAmphitheaterTeam::UpdateState()
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTableAmphitheaterTeam::UpdateState requested.");
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE, "update %s set state = %d where state= %d ",
		_get_table(), AmphitheaterTeam::enumUse, AmphitheaterTeam::enumPromotion) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "AmphitheaterTeam update state SQL build overflow. target_state={}, source_state={}", static_cast<int>(AmphitheaterTeam::enumUse), static_cast<int>(AmphitheaterTeam::enumPromotion));
		return false;
	}
	short sExec = exec_sql_direct( g_sql );
	if (!DBOK(sExec))
	{
		ToLogService("map", "AmphitheaterTeam update state execute failed. target_state={}, source_state={}, exec_result={}", static_cast<int>(AmphitheaterTeam::enumUse), static_cast<int>(AmphitheaterTeam::enumPromotion), sExec);
		return false;
	}
	if (DBNODATA(sExec))
	{
		ToLogService("map", "AmphitheaterTeam update state returned DBNODATA. target_state={}, source_state={}", static_cast<int>(AmphitheaterTeam::enumUse), static_cast<int>(AmphitheaterTeam::enumPromotion));
		return false;
	}
	ToLogService("map", "AmphitheaterTeam update state succeeded. affected_rows={}", get_affected_rows());
	return true;
}

bool CTableAmphitheaterTeam::CloseReliveByState(int &statenum )
{
	ToLogService("map", "CTableAmphitheaterTeam::CloseReliveByState requested.");
	string buf[1];
	char param[] = "count(*)";
	char filter[80];
	
	if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "state = %d ", AmphitheaterTeam::enumUse) < 0)
	{
		ToLogService("map", "AmphitheaterTeam close relive by state filter build overflow. state={}", static_cast<int>(AmphitheaterTeam::enumUse));
		return false;
	}
	int r = _get_row(buf, 1, param, filter);
	int	r1 = get_affected_rows();
	if ( DBOK(r) && r1 > 0)
	{
		statenum = Str2Int(buf[0]);
		ToLogService("map", "AmphitheaterTeam close relive by state succeeded. state={}, state_count={}", static_cast<int>(AmphitheaterTeam::enumUse), statenum);
		return true;
	}
	ToLogService("map", "AmphitheaterTeam close relive by state lookup failed. state={}, get_row_result={}, affected_rows={}", static_cast<int>(AmphitheaterTeam::enumUse), r, r1);
	return false;
	
}

bool CTableAmphitheaterTeam::CleanMapFlag(int teamid1,int teamid2)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTableAmphitheaterTeam::CleanMapFlag requested. team1_id={}, team2_id={}", teamid1, teamid2);
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE, "update %s set mapflag = null where id= %d or id = %d",
		_get_table(), teamid1, teamid2) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "AmphitheaterTeam clean mapflag SQL build overflow. team1_id={}, team2_id={}", teamid1, teamid2);
		return false;
	}
	short sExec = exec_sql_direct( g_sql );
	if (!DBOK(sExec))
	{
		ToLogService("map", "AmphitheaterTeam clean mapflag execute failed. team1_id={}, team2_id={}, exec_result={}", teamid1, teamid2, sExec);
		return false;
	}
	if (DBNODATA(sExec))
	{
		ToLogService("map", "AmphitheaterTeam clean mapflag returned DBNODATA. team1_id={}, team2_id={}", teamid1, teamid2);
		return false;
	}
	if (get_affected_rows() < 1 || get_affected_rows() > 2)
	{
		ToLogService("map", "AmphitheaterTeam clean mapflag affected unexpected row-count. team1_id={}, team2_id={}, affected_rows={}", teamid1, teamid2, get_affected_rows());
		return false;
	}
	ToLogService("map", "AmphitheaterTeam clean mapflag succeeded. team1_id={}, team2_id={}, affected_rows={}", teamid1, teamid2, get_affected_rows());
	return true;
	
}

bool CTableAmphitheaterTeam::GetStateByTeamid( int teamid, int &state )
{
	ToLogService("map", "CTableAmphitheaterTeam::GetStateByTeamid requested. team_id={}", teamid);
	string buf[1];
	char param[] = "state";
	char filter[80];
	
	if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "id = %d ", teamid) < 0)
	{
		ToLogService("map", "AmphitheaterTeam get state by team filter build overflow. team_id={}", teamid);
		return false;
	}
	int r = _get_row(buf, 1, param, filter);
	int	r1 = get_affected_rows();
	if ( DBOK(r) && r1 > 0)
	{
		state = Str2Int(buf[0]);
		ToLogService("map", "AmphitheaterTeam get state by team succeeded. team_id={}, state={}", teamid, state);
		return true;
	}
	ToLogService("map", "AmphitheaterTeam get state by team lookup failed. team_id={}, get_row_result={}, affected_rows={}", teamid, r, r1);
	return false;
}

//personinfo 
bool CTablePersoninfo::Init( void )
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTablePersoninfo::Init requested. table={}", _get_table());
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE, "select atorID from %s where 1=2", _get_table()) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "Personinfo init SQL build overflow. table={}", _get_table());
		return false;
	}

	short sExec =  exec_sql_direct(g_sql);
	if (!DBOK(sExec))
	{
		ToLogService("map", "Personinfo init execute failed. table={}, exec_result={}", _get_table(), sExec);
		//MessageBox(0, "(AmphitheaterSetting)", "", MB_OK);
		char buffer[255];
		if (_snprintf_s(buffer, sizeof(buffer), _TRUNCATE, RES_STRING(GM_GAMEDB_CPP_00001), "personinfo") < 0)
		{
			ToLogService("errors", "error message format overflow: personinfo");
		}
		MessageBox(0, buffer, RES_STRING(GM_GAMEDB_CPP_00002), MB_OK);
		return false;
	}

	ToLogService("map", "Personinfo init succeeded. table={}", _get_table());
	return true;
}

//birthday
bool CTablePersoninfo::GetPersonBirthday( int chaid, int &birthday )
{
	ToLogService("map", "CTablePersoninfo::GetPersonBirthday requested. actor_id={}", chaid);
	string buf[1];
	char param[] = "birthday";
	char filter[80];
	
	if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "atorID = %d ", chaid) < 0)
	{
		ToLogService("map", "Personinfo get birthday filter build overflow. actor_id={}", chaid);
		return false;
	}

	int r = _get_row(buf, 1, param, filter);
	int	r1 = get_affected_rows();
	if ( DBOK(r) && r1 > 0)
	{
		if(strcmp(buf[0].c_str() ,"NULL") == 0)
		{
			ToLogService("map", "Personinfo get birthday returned NULL birthday. actor_id={}", chaid);
			return false;
		}
		else
			birthday = Str2Int(buf[0]);
		ToLogService("map", "Personinfo get birthday succeeded. actor_id={}, birthday={}", chaid, birthday);
		return true;
	}
	ToLogService("map", "Personinfo get birthday lookup failed. actor_id={}, get_row_result={}, affected_rows={}", chaid, r, r1);
	return false;
}

// End

bool CTableResource::Init(void)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTableResource::Init requested. table={}", _get_table());
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE, "select \
				id, atorID, type_id, content \
				from %s \
				where 1=2", \
				_get_table()) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "Resource init SQL build overflow. table={}", _get_table());
		return false;
	}
	if (strlen(g_sql) >= SQL_MAXLEN)
	{
		//FILE	*pf = fopen("log\\SQL.txt", "a+");
		FILE	*pf = fopen("log\\SQLsentence_length_slopover.txt", "a+");
		if (pf)
		{
			fprintf(pf, "%s\n\n", g_sql);
			fclose(pf);
		}
		//LG("enter_map", "SQL!\n");
		ToLogService("map", "Resource init exceeded SQL_MAXLEN. table={}, sql_length={}", _get_table(), strlen(g_sql));
		return false;
	}
	short sExec =  exec_sql_direct(g_sql);
	if (!DBOK(sExec))
	{
		ToLogService("map", "Resource init execute failed. table={}, exec_result={}", _get_table(), sExec);
		//MessageBox(0, "(resource)", "", MB_OK);
		char buffer[255];
		if (_snprintf_s(buffer, sizeof(buffer), _TRUNCATE, RES_STRING(GM_GAMEDB_CPP_00001), "resource") < 0)
		{
			ToLogService("errors", "error message format overflow: resource");
		}
		MessageBox(0, buffer, RES_STRING(GM_GAMEDB_CPP_00002), MB_OK);
		return false;
	}

	ToLogService("map", "Resource init succeeded. table={}", _get_table());
	return true;
}

bool CTableResource::Create(long &lDBID, long lChaId, long lTypeId)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTableResource::Create requested. actor_id={}, type_id={}", lChaId, lTypeId);
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE, "insert %s (atorID, type_id) output inserted.id \
					values(%d, %d) ", _get_table(),
		lChaId, lTypeId) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "Resource create SQL build overflow. actor_id={}, type_id={}", lChaId, lTypeId);
		return false;
	}

	if (strlen(g_sql) >= SQL_MAXLEN)
	{
		//FILE	*pf = fopen("log\\SQL.txt", "a+");
		FILE	*pf = fopen("log\\SQLsentence_length_slopover.txt", "a+");
		if (pf)
		{
			fprintf(pf, "%s\n\n", g_sql);
			fclose(pf);
		}
		//LG("enter_map", "SQL!\n");
		ToLogService("map", "Resource create exceeded SQL_MAXLEN. actor_id={}, type_id={}, sql_length={}", lChaId, lTypeId, strlen(g_sql));
		return false;
	}
	if (TryExecuteInsertReturningLong(_db, _hdbc, g_sql, lDBID, "Resource create"))
	{
		ToLogService("map", "Resource create succeeded. actor_id={}, type_id={}, db_id={}", lChaId, lTypeId, lDBID);
		return true;
	}

	ToLogService("map", "Resource create execute failed. actor_id={}, type_id={}", lChaId, lTypeId);
	return false;
}

bool CTableResource::ReadKitbagData(CCharacter *pCha)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTableResource::ReadKitbagData requested. cha_id={}", pCha ? pCha->GetID() : 0);
	if (!pCha)
	{
		//LG("enter_map", ".\n");
		ToLogService("map", "Load resource database error,character is inexistence");
		return false;
	}
	CPlayer* pOwner = pCha->GetPlayer();
	if (!pOwner)
	{
		ToLogService("map", "Resource read kitbag data failed: character has no owner player. cha_id={}", pCha->GetID());
		return false;
	}
	if (pCha->GetKitbagRecDBID() == 0)
	{
		long	lDBID;
		if (!Create(lDBID, pOwner->GetDBChaId(), enumRESDB_TYPE_KITBAG))
		{
			ToLogService("map", "Resource read kitbag data create failed. db_cha_id={}, resource_type={}", pOwner->GetDBChaId(), static_cast<int>(enumRESDB_TYPE_KITBAG));
			return false;
		}
		pCha->SetKitbagRecDBID(lDBID);
		ToLogService("map", "Resource read kitbag data created missing record. db_cha_id={}, db_id={}", pOwner->GetDBChaId(), lDBID);
	}

	int nIndex = 0;
	char param[] = "atorID, type_id, content";
	char filter[80];
	if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "id=%d", pCha->GetKitbagRecDBID()) < 0)
	{
		ToLogService("map", "Resource read kitbag data filter build overflow. resource_id={}", pCha->GetKitbagRecDBID());
		return false;
	}
	int r = _get_row3(g_buf, g_cnCol, param, filter);
	int	r1 = get_affected_rows();
	if (DBOK(r) && r1 == 1)
	{
		int loadedChaId = 0;
		if (!TryParseSqlIntLiteral(g_buf[nIndex++].c_str(), loadedChaId) || loadedChaId < 0)
		{
			ToLogService("map", "Resource read kitbag data rejected invalid owner literal. resource_id={}, raw_owner={}", pCha->GetKitbagRecDBID(), g_buf[nIndex - 1]);
			return false;
		}
		int loadedType = 0;
		if (!TryParseSqlIntLiteral(g_buf[nIndex++].c_str(), loadedType))
		{
			ToLogService("map", "Resource read kitbag data rejected invalid type literal. resource_id={}, raw_type={}", pCha->GetKitbagRecDBID(), g_buf[nIndex - 1]);
			return false;
		}
		DWORD	dwChaId = static_cast<DWORD>(loadedChaId);
		char	chType = static_cast<char>(loadedType);
		if (dwChaId != pOwner->GetDBChaId() || chType != enumRESDB_TYPE_KITBAG)
		{
			//LG("enter_map", ".\n");
			ToLogService("map", "Resource read kitbag data owner/type mismatch. db_cha_id={}, loaded_cha_id={}, loaded_type={}, resource_id={}", pOwner->GetDBChaId(), dwChaId, chType, pCha->GetKitbagRecDBID());
			return false;
		}
		if (!pCha->String2KitbagData(g_buf[nIndex++]))
		{
			//LG("enter_map", ".\n");
			ToLogService("map", "kitbag data check sum error.");
			//LG("", "%sresource_id %u.\n", pCha->GetLogName(), pCha->GetKitbagRecDBID());
			ToLogService("errors", LogLevel::Error, "character({}) kitbag data(resource_id {}) check sum error.", pCha->GetLogName(), pCha->GetKitbagRecDBID());
			return false;
		}
	}
	else
	{
		//LG("enter_map", "_get_row()%d.\n", r);
		ToLogService("map", "Resource read kitbag data row fetch failed. resource_id={}, get_row_result={}, affected_rows={}", pCha->GetKitbagRecDBID(), r, r1);
		return false;
	}
	//LG("enter_map", ".\n");
	ToLogService("map", "Resource read kitbag data succeeded. resource_id={}, db_cha_id={}", pCha->GetKitbagRecDBID(), pOwner->GetDBChaId());
	return true;
}

bool CTableResource::SaveKitbagData(CCharacter *pCha)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTableResource::SaveKitbagData requested. cha_id={}", pCha ? pCha->GetID() : 0);
	if(!pCha)
	{
		ToLogService("map", "Resource save kitbag data failed: null character.");
		return false;
	}
	CPlayer* pOwner = pCha->GetPlayer();
	if (!pOwner)
	{
		ToLogService("map", "Resource save kitbag data failed: character has no owner player. cha_id={}", pCha->GetID());
		return false;
	}
	if(!pCha->IsValid())
	{
		ToLogService("map", "Resource save kitbag data failed: invalid character. db_cha_id={}", pOwner->GetDBChaId());
		return false;
	}

	//LG("enter_map", "!\n");
	g_kitbag[0] = 0;
	if (!KitbagData2String(&pCha->m_CKitbag, g_kitbag, defKITBAG_DATA_STRING_LEN))
	{
		//LG("enter_map", "%s\t!\n", pCha->GetLogName());
		ToLogService("map", "character {}\tsave data(kitbag) error!", pCha->GetLogName());
		return false;
	}
	//LG("enter_map", "\n");

	char sql[256];
	if (_snprintf_s(sql, sizeof(sql), _TRUNCATE, "update %s set content=? where id=?",
		_get_table()) < 0)
	{
		ToLogService("map", "Resource save kitbag data SQL build overflow. resource_id={}, db_cha_id={}", pCha->GetKitbagRecDBID(), pOwner->GetDBChaId());
		return false;
	}

	const std::string kitbagText(g_kitbag);
	SQLLEN affectedRows = 0;
	if (!ExecutePreparedTextUpdateById(_db, _hdbc, sql, "Resource save kitbag data",
		kitbagText, static_cast<SQLINTEGER>(pCha->GetKitbagRecDBID()), affectedRows))
	{
		ToLogService("map", "Resource save kitbag data execute failed. log_name={}, resource_id={}, payload_length={}",
			pCha->GetLogName(), pCha->GetKitbagRecDBID(), kitbagText.length());
		return false;
	}
	//LG("enter_map", ".\n");
	if (affectedRows != 1)
	{
		ToLogService("map", "Resource save kitbag data affected unexpected row-count. resource_id={}, affected_rows={}", pCha->GetKitbagRecDBID(), affectedRows);
		return false;
	}
	ToLogService("map", "Resource save kitbag data succeeded. resource_id={}, db_cha_id={}", pCha->GetKitbagRecDBID(), pOwner->GetDBChaId());
	return true;
}

bool CTableResource::ReadKitbagTmpData(CCharacter *pCha)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTableResource::ReadKitbagTmpData(character) requested. cha_id={}", pCha ? pCha->GetID() : 0);
    if (!pCha)
	{
		//LG("enter_map", ".\n");
		ToLogService("map", "Load resource database error,character is inexistence.");
		return false;
	}
	CPlayer* pOwner = pCha->GetPlayer();
	if (!pOwner)
	{
		ToLogService("map", "Resource read temp kitbag data failed: character has no owner player. cha_id={}", pCha->GetID());
		return false;
	}
	if (pCha->GetKitbagTmpRecDBID() == 0)
	{
		long	lDBID;
		if (!Create(lDBID, pOwner->GetDBChaId(), enumRESDB_TYPE_KITBAGTMP))
		{
			ToLogService("map", "Resource read temp kitbag data create failed. db_cha_id={}, resource_type={}", pOwner->GetDBChaId(), static_cast<int>(enumRESDB_TYPE_KITBAGTMP));
			return false;
		}
		pCha->SetKitbagTmpRecDBID(lDBID);
		ToLogService("map", "Resource read temp kitbag data created missing record. db_cha_id={}, db_id={}", pOwner->GetDBChaId(), lDBID);
	}

	int nIndex = 0;
	char param[] = "atorID, type_id, content";
	char filter[80];
	if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "id=%d", pCha->GetKitbagTmpRecDBID()) < 0)
	{
		ToLogService("map", "Resource read temp kitbag data filter build overflow. resource_id={}", pCha->GetKitbagTmpRecDBID());
		return false;
	}
	int r = _get_row3(g_buf, g_cnCol, param, filter);
	int	r1 = get_affected_rows();
	if (DBOK(r) && r1 == 1)
	{
		int loadedChaId = 0;
		if (!TryParseSqlIntLiteral(g_buf[nIndex++].c_str(), loadedChaId) || loadedChaId < 0)
		{
			ToLogService("map", "Resource read temp kitbag data rejected invalid owner literal. resource_id={}, raw_owner={}", pCha->GetKitbagTmpRecDBID(), g_buf[nIndex - 1]);
			return false;
		}
		int loadedType = 0;
		if (!TryParseSqlIntLiteral(g_buf[nIndex++].c_str(), loadedType))
		{
			ToLogService("map", "Resource read temp kitbag data rejected invalid type literal. resource_id={}, raw_type={}", pCha->GetKitbagTmpRecDBID(), g_buf[nIndex - 1]);
			return false;
		}
		DWORD	dwChaId = static_cast<DWORD>(loadedChaId);
		char	chType = static_cast<char>(loadedType);
		if (dwChaId != pOwner->GetDBChaId() || chType != enumRESDB_TYPE_KITBAGTMP)
		{
			//LG("enter_map", ".\n");
			ToLogService("map", "Resource read temp kitbag data owner/type mismatch. db_cha_id={}, loaded_cha_id={}, loaded_type={}, resource_id={}", pOwner->GetDBChaId(), dwChaId, chType, pCha->GetKitbagTmpRecDBID());
			return false;
		}
		if (!pCha->String2KitbagTmpData(g_buf[nIndex++]))
		{
			//LG("enter_map", ".\n");
			ToLogService("map", "Temp kitbag data check sum error.");
			//LG("", "%sresource_id %u.\n", pCha->GetLogName(), pCha->GetKitbagTmpRecDBID());
			ToLogService("errors", LogLevel::Error, "character({}) temp kitbag data(resource_id {})check sum error.", pCha->GetLogName(), pCha->GetKitbagTmpRecDBID());
			return false;
		}
	}
	else
	{
		//LG("enter_map", "_get_row()%d.\n", r);
		ToLogService("map", "Resource read temp kitbag data row fetch failed. resource_id={}, get_row_result={}, affected_rows={}", pCha->GetKitbagTmpRecDBID(), r, r1);
		return false;
	}
	//LG("enter_map", ".\n");
	ToLogService("map", "Resource read temp kitbag data succeeded. resource_id={}, db_cha_id={}", pCha->GetKitbagTmpRecDBID(), pOwner->GetDBChaId());

	return true;
}

bool CTableResource::ReadKitbagTmpData(long lRecDBID, string& strData)
{
	ToLogService("store", "CTableResource::ReadKitbagTmpData(resource) requested. resource_id={}", lRecDBID);
	if(lRecDBID == 0)
	{
		ToLogService("store", "Resource read temp kitbag data failed: zero resource id.");
		return false;
	}

	BOOL ret = false;

	const char *sql_syntax = "select content from %s where id = ?";
	char sql[SQL_MAXLEN];
	if (_snprintf_s(sql, sizeof(sql), _TRUNCATE, sql_syntax, _get_table()) < 0)
	{
		ToLogService("store", "Resource read temp kitbag data SQL build overflow. resource_id={}", lRecDBID);
		return false;
	}

	// 
	SQLRETURN sqlret = SQL_SUCCESS;
	std::lock_guard<std::recursive_mutex> dbLock(_db->connection_mutex());
	ScopedSqlStatement stmt(_hdbc);
	SQLHSTMT hstmt = stmt.get();

	try
	{
		sqlret = stmt.AllocResult();
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(_hdbc, SQL_HANDLE_DBC, sqlret);
			ToLogService("store", "Resource read temp kitbag data SQLAllocHandle failed. resource_id={}, sqlret={}", lRecDBID, static_cast<int>(sqlret));
			throw 1;
		}

		sqlret = stmt.SetQueryTimeout();
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			ToLogService("store", "Resource read temp kitbag data SQLSetStmtAttr failed. resource_id={}, sqlret={}", lRecDBID, static_cast<int>(sqlret));
			throw 2;
		}

		sqlret = SQLPrepare(hstmt, reinterpret_cast<SQLCHAR*>(sql), SQL_NTS);
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			ToLogService("store", "Resource read temp kitbag data SQLPrepare failed. resource_id={}, sqlret={}", lRecDBID, static_cast<int>(sqlret));
			throw 3;
		}

		SQLINTEGER recIDParam = static_cast<SQLINTEGER>(lRecDBID);
		SQLLEN recIDInd = 0;
		sqlret = SQLBindParameter(hstmt, 1, SQL_PARAM_INPUT, SQL_C_SLONG, SQL_INTEGER,
			0, 0, &recIDParam, 0, &recIDInd);
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			throw 4;
		}

		sqlret = SQLExecute(hstmt);
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			ToLogService("store", "Resource read temp kitbag data SQLExecute failed. resource_id={}, sqlret={}", lRecDBID, static_cast<int>(sqlret));
			throw 5;
		}

		SqlTextColumn<MAX_DATALEN> contentCol;
		sqlret = SQLBindCol(hstmt, 1, SQL_C_CHAR, contentCol.data(), contentCol.capacity(), &contentCol.length);
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			throw 6;
		}

		sqlret = SQLFetch(hstmt);
		if (DBOK(sqlret))
		{
			if (sqlret != SQL_SUCCESS)
			{
				handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			}
			strData = contentCol.str();
		}
		else if (!DBNODATA(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			throw 7;
		}
		if (strData.empty())
		{
			ToLogService("store", "Resource read temp kitbag data returned empty content. resource_id={}", lRecDBID);
		}
		ret = true;
	}catch(int&e)
	{
		//LG("Store_msg", "ReadKitbagTmpData ODBC %d\n",e);
		ToLogService("store", "Resource read temp kitbag data ODBC interface transfer error. resource_id={}, position_id={}", lRecDBID, e);
	}catch (...)
	{
		ToLogService("store", "Unknown exception raised when reading temp kitbag data. resource_id={}", lRecDBID);
	}

	if (ret)
	{
		ToLogService("store", "Resource read temp kitbag data succeeded. resource_id={}, content_length={}", lRecDBID, strData.length());
	}
	return ret;
}

bool CTableResource::SaveKitbagTmpData(long lRecDBID, const string& strData)
{
	CDbScratchScope dbScratchScope;
	ToLogService("store", "CTableResource::SaveKitbagTmpData(resource) requested. resource_id={}, content_length={}", lRecDBID, strData.length());
	if(lRecDBID == 0)
	{
		ToLogService("store", "Resource save temp kitbag data failed: zero resource id.");
		return false;
	}

	char sql[256];
	if (_snprintf_s(sql, sizeof(sql), _TRUNCATE, "update %s set content=? where id=?",
		_get_table()) < 0)
	{
		ToLogService("store", "Resource save temp kitbag data SQL build overflow. resource_id={}", lRecDBID);
		return false;
	}

	SQLLEN affectedRows = 0;
	if (!ExecutePreparedTextUpdateById(_db, _hdbc, sql, "Resource save temp kitbag data",
		strData, static_cast<SQLINTEGER>(lRecDBID), affectedRows))
	{
		ToLogService("store", "Resource save temp kitbag data execute failed. resource_id={}, payload_length={}", lRecDBID, strData.length());
		return false;
	}
	//LG("Store_msg", ".\n");
	if (affectedRows != 1)
	{
		ToLogService("store", "Resource save temp kitbag data affected unexpected row-count. resource_id={}, affected_rows={}", lRecDBID, affectedRows);
		return false;
	}
	ToLogService("store", "Resource save temp kitbag data succeeded. resource_id={}", lRecDBID);
	return true;
}

bool CTableResource::SaveKitbagTmpData(CCharacter *pCha)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTableResource::SaveKitbagTmpData(character) requested. cha_id={}", pCha ? pCha->GetID() : 0);
    if(!pCha)
	{
		ToLogService("map", "Resource save temp kitbag data failed: null character.");
		return false;
	}
	CPlayer* pOwner = pCha->GetPlayer();
	if (!pOwner)
	{
		ToLogService("map", "Resource save temp kitbag data failed: character has no owner player. cha_id={}", pCha->GetID());
		return false;
	}
	if(!pCha->IsValid())
	{
		ToLogService("map", "Resource save temp kitbag data failed: invalid character. db_cha_id={}", pOwner->GetDBChaId());
		return false;
	}

	g_kitbagTmp[0] = 0;
	if (!KitbagData2String(pCha->m_pCKitbagTmp, g_kitbagTmp, defKITBAG_DATA_STRING_LEN))
	{
		//LG("enter_map", "%s\t!\n", pCha->GetLogName());
		ToLogService("map", "character {}\tsave data(temp kitbag)error!", pCha->GetLogName());
		return false;
	}

	char sql[256];
	if (_snprintf_s(sql, sizeof(sql), _TRUNCATE, "update %s set content=? where id=?",
		_get_table()) < 0)
	{
		ToLogService("map", "Resource save temp kitbag data SQL build overflow. resource_id={}, db_cha_id={}", pCha->GetKitbagTmpRecDBID(), pOwner->GetDBChaId());
		return false;
	}

	const std::string kitbagTmpText(g_kitbagTmp);
	SQLLEN affectedRows = 0;
	if (!ExecutePreparedTextUpdateById(_db, _hdbc, sql, "Resource save temp kitbag data",
		kitbagTmpText, static_cast<SQLINTEGER>(pCha->GetKitbagTmpRecDBID()), affectedRows))
	{
		ToLogService("map", "Resource save temp kitbag data execute failed. log_name={}, resource_id={}, payload_length={}",
			pCha->GetLogName(), pCha->GetKitbagTmpRecDBID(), kitbagTmpText.length());
		return false;
	}
	//LG("enter_map", ".\n");
	if (affectedRows != 1)
	{
		ToLogService("map", "Resource save temp kitbag data affected unexpected row-count. resource_id={}, affected_rows={}", pCha->GetKitbagTmpRecDBID(), affectedRows);
		return false;
	}
	ToLogService("map", "Resource save temp kitbag data succeeded. resource_id={}, db_cha_id={}", pCha->GetKitbagTmpRecDBID(), pOwner->GetDBChaId());
	return true;
}

bool CTableResource::ReadBankData(CPlayer *pCPly, char chBankNO)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTableResource::ReadBankData requested. has_player={}, bank_no={}", pCPly ? 1 : 0, static_cast<int>(chBankNO));
	if (!pCPly)
	{
		//LG("enter_map", ".\n");
		ToLogService("map", "Resource read bank data failed: null player.");
		return false;
	}
	if (pCPly->GetCurBankNum() == 0)
	{
		long	lDBID;
		if (!Create(lDBID, pCPly->GetDBChaId(), enumRESDB_TYPE_BANK))
		{
			ToLogService("map", "Resource read bank data create failed. db_cha_id={}, bank_type={}", pCPly->GetDBChaId(), static_cast<int>(enumRESDB_TYPE_BANK));
			return false;
		}
		pCPly->AddBankDBID(lDBID);
		ToLogService("map", "Resource read bank data created missing bank record. db_cha_id={}, db_id={}", pCPly->GetDBChaId(), lDBID);
	}

	const int bankCount = static_cast<int>(pCPly->GetCurBankNum());
	if (bankCount < 0 || bankCount > SCHAR_MAX)
	{
		ToLogService("map", "Resource read bank data failed: bank count out of supported range. db_cha_id={}, cur_bank_num={}", pCPly->GetDBChaId(), bankCount);
		return false;
	}

	int	chStart, chEnd;
	if (chBankNO < 0)
	{
		chStart = 0;
		chEnd = bankCount - 1;
	}
	else
	{
		if (static_cast<int>(chBankNO) >= bankCount)
		{
			ToLogService("map", "Resource read bank data failed: bank index out of range. db_cha_id={}, bank_no={}, cur_bank_num={}", pCPly->GetDBChaId(), static_cast<int>(chBankNO), bankCount);
			return false;
		}
		chStart = chEnd = chBankNO;
	}

	int nIndex = 0;
	char param[] = "atorID, type_id, content";
	char filter[80];
	int r;
	int	r1;
	for (int i = chStart; i <= chEnd; i++)
	{
		nIndex = 0;
		if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "id=%d", pCPly->GetBankDBID(i)) < 0)
		{
			ToLogService("map", "Resource read bank data filter build overflow. db_cha_id={}, bank_no={}, resource_id={}", pCPly->GetDBChaId(), static_cast<int>(i), pCPly->GetBankDBID(i));
			return false;
		}
		r = _get_row3(g_buf, g_cnCol, param, filter);
		r1 = get_affected_rows();
		if (DBOK(r) && r1 == 1)
		{
			int loadedChaId = 0;
			if (!TryParseSqlIntLiteral(g_buf[nIndex++].c_str(), loadedChaId) || loadedChaId < 0)
			{
				ToLogService("map", "Resource read bank data rejected invalid owner literal. db_cha_id={}, bank_no={}, resource_id={}, raw_owner={}",
					pCPly->GetDBChaId(), static_cast<int>(i), pCPly->GetBankDBID(i), g_buf[nIndex - 1]);
				return false;
			}
			int loadedType = 0;
			if (!TryParseSqlIntLiteral(g_buf[nIndex++].c_str(), loadedType))
			{
				ToLogService("map", "Resource read bank data rejected invalid type literal. db_cha_id={}, bank_no={}, resource_id={}, raw_type={}",
					pCPly->GetDBChaId(), static_cast<int>(i), pCPly->GetBankDBID(i), g_buf[nIndex - 1]);
				return false;
			}
			DWORD	dwChaId = static_cast<DWORD>(loadedChaId);
			char	chType = static_cast<char>(loadedType);
			if (dwChaId != pCPly->GetDBChaId() || chType != enumRESDB_TYPE_BANK)
			{
				//LG("enter_map", ".\n");
				ToLogService("map", "Resource read bank data owner/type mismatch. db_cha_id={}, loaded_cha_id={}, loaded_type={}, bank_no={}, resource_id={}", pCPly->GetDBChaId(), dwChaId, chType, static_cast<int>(i), pCPly->GetBankDBID(i));
				return false;
			}
			if (!pCPly->String2BankData(i, g_buf[nIndex++]))
			{
				//LG("enter_map", ".\n");
				ToLogService("map", "Resource read bank data checksum error. db_cha_id={}, bank_no={}, resource_id={}", pCPly->GetDBChaId(), static_cast<int>(i), pCPly->GetBankDBID(i));
				//LG("", "%uresource_id %u.\n", pCPly->GetDBChaId(), pCPly->GetBankDBID(i));
				ToLogService("errors", LogLevel::Error, "player ({}) bank data(resource_id {})check sum error.", pCPly->GetDBChaId(), pCPly->GetBankDBID(i));
				return false;
			}
			ToLogService("map", "Resource read bank data loaded bank slot. db_cha_id={}, bank_no={}, resource_id={}", pCPly->GetDBChaId(), static_cast<int>(i), pCPly->GetBankDBID(i));
		}
		else
		{
			//LG("enter_map", "_get_row()%d.\n", r);
			ToLogService("map", "Resource read bank data get_row failed. db_cha_id={}, bank_no={}, resource_id={}, get_row_result={}, affected_rows={}, filter={}", pCPly->GetDBChaId(), static_cast<int>(i), pCPly->GetBankDBID(i), r, r1, filter);
			return false;
		}
	}
	//LG("enter_map", ".\n");
	ToLogService("map", "Resource read bank data succeeded. db_cha_id={}, bank_range={}..{}", pCPly->GetDBChaId(), static_cast<int>(chStart), static_cast<int>(chEnd));
	return true;
}

bool CTableResource::SaveBankData(CPlayer *pCPly, char chBankNO, bool bResetSaveFlagOnSuccess)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTableResource::SaveBankData requested. has_player={}, bank_no={}", pCPly ? 1 : 0, static_cast<int>(chBankNO));
	if(!pCPly)
	{
		ToLogService("map", "Resource save bank data failed: null player.");
		return false;
	}
	if (!pCPly->IsValid())
	{
		ToLogService("map", "Resource save bank data failed: invalid player. db_cha_id={}", pCPly->GetDBChaId());
		return false;
	}
	if (pCPly->GetCurBankNum() == 0)
	{
		ToLogService("map", "Resource save bank data skipped: no banks. db_cha_id={}", pCPly->GetDBChaId());
		return true;
	}

	const int bankCount = static_cast<int>(pCPly->GetCurBankNum());
	if (bankCount < 0 || bankCount > SCHAR_MAX)
	{
		ToLogService("map", "Resource save bank data failed: bank count out of supported range. db_cha_id={}, cur_bank_num={}", pCPly->GetDBChaId(), bankCount);
		return false;
	}

	int	chStart, chEnd;
	if (chBankNO < 0)
	{
		chStart = 0;
		chEnd = bankCount - 1;
	}
	else
	{
		if (static_cast<int>(chBankNO) >= bankCount)
		{
			ToLogService("map", "Resource save bank data failed: bank index out of range. db_cha_id={}, bank_no={}, cur_bank_num={}", pCPly->GetDBChaId(), static_cast<int>(chBankNO), bankCount);
			return false;
		}
		chStart = chEnd = chBankNO;
	}

	//LG("enter_map", "!\n");

	char sql[256];
	if (_snprintf_s(sql, sizeof(sql), _TRUNCATE, "update %s set content=? where id=?",
		_get_table()) < 0)
	{
		ToLogService("map", "Resource save bank data SQL build overflow. db_cha_id={}", pCPly->GetDBChaId());
		return false;
	}

	std::vector<int> savedBanks;
	for (int i = chStart; i <= chEnd; i++)
	{
		if (!pCPly->BankWillSave(i))
			continue;
		g_kitbag[0] = 0;
		if (!KitbagData2String(pCPly->GetBank(i), g_kitbag, defKITBAG_DATA_STRING_LEN))
		{
			//LG("enter_map", "%u\t!\n", pCPly->GetBankDBID(i));
			ToLogService("map", "Resource save bank data serialization failed. db_cha_id={}, bank_no={}, resource_id={}", pCPly->GetDBChaId(), static_cast<int>(i), pCPly->GetBankDBID(i));
			return false;
		}
		//LG("enter_map", "\n");

		const std::string bankText(g_kitbag);
		SQLLEN affectedRows = 0;
		if (!ExecutePreparedTextUpdateById(_db, _hdbc, sql, "Resource save bank data",
			bankText, static_cast<SQLINTEGER>(pCPly->GetBankDBID(i)), affectedRows))
		{
			ToLogService("map", "Resource save bank data execute failed. db_cha_id={}, bank_no={}, resource_id={}, payload_length={}",
				pCPly->GetDBChaId(), static_cast<int>(i), pCPly->GetBankDBID(i), bankText.length());
			return false;
		}
		if (affectedRows != 1)
		{
			ToLogService("map", "Resource save bank data affected unexpected row-count. db_cha_id={}, bank_no={}, resource_id={}, affected_rows={}", pCPly->GetDBChaId(), static_cast<int>(i), pCPly->GetBankDBID(i), affectedRows);
			return false;
		}
		ToLogService("map", "Resource save bank data saved bank slot. db_cha_id={}, bank_no={}, resource_id={}", pCPly->GetDBChaId(), static_cast<int>(i), pCPly->GetBankDBID(i));
		savedBanks.push_back(i);
	}
	if (bResetSaveFlagOnSuccess)
	{
		for (std::vector<int>::const_iterator it = savedBanks.begin(); it != savedBanks.end(); ++it)
		{
			pCPly->SetBankSaveFlag(*it, false);
		}
	}
	//LG("enter_map", "[%d->%d].\n", chStart, chEnd);
	ToLogService("map", "Resource save bank data succeeded. db_cha_id={}, bank_range={}..{}", pCPly->GetDBChaId(), static_cast<int>(chStart), static_cast<int>(chEnd));
	return true;
}

bool CTableMapMask::Init(void)
{
	CDbScratchScope dbScratchScope;
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE, "select \
				id, atorID, content1, content2, content3, content4, content5 \
				from %s \
				where 1=2", \
				_get_table()) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "MapMask init SQL build overflow. table={}", _get_table());
		return false;
	}
	if (strlen(g_sql) >= SQL_MAXLEN)
	{
		//FILE	*pf = fopen("log\\SQL.txt", "a+");
		FILE	*pf = fopen("log\\SQLsentence_length_slopover.txt", "a+");
		if (pf)
		{
			fprintf(pf, "%s\n\n", g_sql);
			fclose(pf);
		}
		//LG("enter_map", "SQL!\n");
		ToLogService("map", "MapMask init exceeded SQL_MAXLEN. table={}, sql_length={}", _get_table(), strlen(g_sql));
		return false;
	}
	short sExec =  exec_sql_direct(g_sql);
	if (!DBOK(sExec))
	{
		//MessageBox(0, "(map_mask)", "", MB_OK);
		char buffer[255];
		if (_snprintf_s(buffer, sizeof(buffer), _TRUNCATE, RES_STRING(GM_GAMEDB_CPP_00001), "map_mask") < 0)
		{
			ToLogService("errors", "error message format overflow: map_mask");
		}
		ToLogService("map", "MapMask init execute failed. table={}, exec_result={}", _get_table(), sExec);
		MessageBox(0, buffer, RES_STRING(GM_GAMEDB_CPP_00002), MB_OK);
		return false;
	}

	ToLogService("map", "MapMask init succeeded. table={}", _get_table());
	return true;
}

bool CTableMapMask::GetColNameByMapName(const char *szMapName, char *szColName, long lColNameLen)
{
	if (!szMapName || !szColName)
	{
		ToLogService("map", "MapMask column lookup failed: null input. map_name_present={}, col_name_present={}", szMapName ? 1 : 0, szColName ? 1 : 0);
		return false;
	}
	const char	*szColBase = "content";
	if (lColNameLen <= 0)
	{
		ToLogService("map", "MapMask column lookup failed: invalid output buffer length. map_name={}, buffer_length={}", szMapName, lColNameLen);
		return false;
	}
	if ((long)strlen(szColBase) + 1 >= lColNameLen)
	{
		ToLogService("map", "MapMask column lookup failed: output buffer too small. map_name={}, buffer_length={}", szMapName, lColNameLen);
		return false;
	}

	char	chIndex = 0;
	if (!strcmp(szMapName, "garner"))
		chIndex = 1;
	else if (!strcmp(szMapName, "magicsea"))
		chIndex = 2;
	else if (!strcmp(szMapName, "darkblue"))
		chIndex = 3;
	else if (!strcmp(szMapName, "winterland"))	// Add by lark.li 20080812 
		chIndex = 4;
	//else if (!strcmp(szMapName, "eastgoaf"))
	//	chIndex = 4;
	//else if (!strcmp(szMapName, "lonetower"))
	//	chIndex = 5;
	else
	{
		ToLogService("map", "MapMask column lookup failed: unsupported map name. map_name={}", szMapName);
		return false;
	}

	if (chIndex < 1 || chIndex > 4)
	{
		ToLogService("map", "MapMask column lookup failed: derived column index out of range. map_name={}, column_index={}", szMapName, static_cast<int>(chIndex));
		return false;
	}
	if (_snprintf_s(szColName, static_cast<size_t>(lColNameLen), _TRUNCATE, "%s%d", szColBase, chIndex) < 0)
	{
		ToLogService("map", "MapMask column lookup build overflow. map_name={}, column_index={}", szMapName, static_cast<int>(chIndex));
		return false;
	}
	if (strcmp(szColName, "content1") != 0 && strcmp(szColName, "content2") != 0 &&
		strcmp(szColName, "content3") != 0 && strcmp(szColName, "content4") != 0)
	{
		ToLogService("map", "MapMask column lookup failed: derived column name rejected. map_name={}, column_name={}", szMapName, szColName);
		return false;
	}
	ToLogService("map", "MapMask column lookup succeeded. map_name={}, column_name={}", szMapName, szColName);
	return true;
}

bool CTableMapMask::Create(long &lDBID, long lChaId)
{
	CDbScratchScope dbScratchScope;
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE, "insert %s (atorID) output inserted.id \
					values(%d) ", _get_table(),
		lChaId) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "MapMask create SQL build overflow. db_cha_id={}", lChaId);
		return false;
	}

	if (strlen(g_sql) >= SQL_MAXLEN)
	{
		//FILE	*pf = fopen("log\\SQL.txt", "a+");
		FILE	*pf = fopen("log\\SQLsentence_length_slopover.txt", "a+");
		if (pf)
		{
			fprintf(pf, "%s\n\n", g_sql);
			fclose(pf);
		}
		//LG("enter_map", "SQL!\n");
		ToLogService("map", "MapMask create exceeded SQL_MAXLEN. db_cha_id={}, sql_length={}", lChaId, strlen(g_sql));
		return false;
	}
	if (TryExecuteInsertReturningLong(_db, _hdbc, g_sql, lDBID, "MapMask create"))
	{
		ToLogService("map", "MapMask create succeeded. db_cha_id={}, db_id={}", lChaId, lDBID);
		return true;
	}

	ToLogService("map", "MapMask create execute failed. db_cha_id={}", lChaId);
	return false;
}

bool CTableMapMask::ReadData(CPlayer *pCPly)
{
	CDbScratchScope dbScratchScope;
	if(!pCPly)
	{
		//LG("enter_map", ".\n");
		ToLogService("map", "MapMask read failed: null player.");
		return false;
	}
	if (!pCPly->IsValid())
	{
		ToLogService("map", "MapMask read failed: invalid player. db_cha_id={}", pCPly->GetDBChaId());
		return false;
	}
	if (pCPly->GetMapMaskDBID() == 0)
	{
		long	lDBID;
		if (!Create(lDBID, pCPly->GetDBChaId()))
		{
			ToLogService("map", "MapMask read create failed. db_cha_id={}", pCPly->GetDBChaId());
			return false;
		}
		pCPly->SetMapMaskDBID(lDBID);
		ToLogService("map", "MapMask read created missing record. db_cha_id={}, db_id={}", pCPly->GetDBChaId(), lDBID);
	}

	char szMaskColName[30];
	if (!GetColNameByMapName(pCPly->GetMaskMapName(), szMaskColName, 30))
	{
		//LG("enter_map", ".\n");
		ToLogService("map", "MapMask read failed: column lookup failed. db_cha_id={}, map_name={}", pCPly->GetDBChaId(), pCPly->GetMaskMapName());
		return false;
	}

	int nIndex = 0;
	char param[80];
	if (_snprintf_s(param, sizeof(param), _TRUNCATE, "atorID, %s", szMaskColName) < 0)
	{
		ToLogService("map", "MapMask read param build overflow. db_cha_id={}, column_name={}", pCPly->GetDBChaId(), szMaskColName);
		return false;
	}
	char filter[80];
	if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "id=%d", pCPly->GetMapMaskDBID()) < 0)
	{
		ToLogService("map", "MapMask read filter build overflow. db_cha_id={}, db_id={}", pCPly->GetDBChaId(), pCPly->GetMapMaskDBID());
		return false;
	}
	int r = _get_row3(g_buf, g_cnCol, param, filter);
	int	r1 = get_affected_rows();
	if (DBOK(r) && r1 > 0)
	{
		DWORD	dwChaId = Str2Int(g_buf[nIndex++]);
		if (dwChaId != pCPly->GetDBChaId())
		{
			//LG("enter_map", ".\n");
			ToLogService("map", "MapMask read owner mismatch. db_cha_id={}, loaded_cha_id={}, db_id={}", pCPly->GetDBChaId(), dwChaId, pCPly->GetMapMaskDBID());
			return false;
		}
		pCPly->SetMapMaskBase64(g_buf[nIndex++].c_str());
		//if (strcmp(g_buf[nIndex-1].c_str(), "0"))
		//	LG("", " %s %u.\n", pCPly->GetMaskMapName(), strlen(g_buf[nIndex-1].c_str()));
	}
	else
	{
		//LG("enter_map", "_get_row()%d.%u\n", r);
		ToLogService("map", "MapMask read get_row failed. db_cha_id={}, db_id={}, get_row_result={}, affected_rows={}, filter={}", pCPly->GetDBChaId(), pCPly->GetMapMaskDBID(), r, r1, filter);
		return false;
	}
	//LG("enter_map", ".\n");
	ToLogService("map", "MapMask read succeeded. db_cha_id={}, db_id={}, map_name={}, content_length={}", pCPly->GetDBChaId(), pCPly->GetMapMaskDBID(), pCPly->GetMaskMapName(), strlen(pCPly->GetMapMaskBase64()));
	return true;
}

bool CTableMapMask::SaveData(CPlayer *pCPly, BOOL bDirect)
{
	CDbScratchScope dbScratchScope;
	if(!pCPly)
	{
		ToLogService("map", "MapMask save failed: null player.");
		return false;
	}
	if (!pCPly->IsValid())
	{
		ToLogService("map", "MapMask save failed: invalid player. db_cha_id={}", pCPly->GetDBChaId());
		return false;
	}

	char szMaskColName[30];
	if (!GetColNameByMapName(pCPly->GetMaskMapName(), szMaskColName, 30))
	{
		//LG("enter_map", ".\n");
		ToLogService("map", "MapMask save failed: column lookup failed. db_cha_id={}, map_name={}", pCPly->GetDBChaId(), pCPly->GetMaskMapName());
		return false;
	}

	//LG("enter_map", "!\n");
	ToLogService("map", "MapMask save started. db_cha_id={}, db_id={}, map_name={}, direct={}", pCPly->GetDBChaId(), pCPly->GetMapMaskDBID(), pCPly->GetMaskMapName(), bDirect ? 1 : 0);
	CTableMapMask::SSaveRequest request;
	request.columnName = szMaskColName;
	request.content = pCPly->GetMapMaskBase64() ? pCPly->GetMapMaskBase64() : "";
	request.dbID = pCPly->GetMapMaskDBID();
	request.chaID = pCPly->GetDBChaId();

	if(!bDirect) 
	{
		AddSaveQuest(request);
		ToLogService("map", "MapMask save queued. db_cha_id={}, db_id={}, column_name={}, payload_length={}",
			pCPly->GetDBChaId(), pCPly->GetMapMaskDBID(), request.columnName, request.content.length());
	}
	else		 
	{
		return _ExecSaveRequest(request);
	}
	return true;
}

// SQL
BOOL CTableMapMask::_ExecSaveRequest(const SSaveRequest& request)
{
	MPTimer t;
	t.Begin();
	if (request.columnName != "content1" && request.columnName != "content2" &&
		request.columnName != "content3" && request.columnName != "content4")
	{
		ToLogService("map", "MapMask save request failed: unsupported column. db_cha_id={}, db_id={}, column_name={}",
			request.chaID, request.dbID, request.columnName);
		return FALSE;
	}
	if (request.dbID <= 0)
	{
		ToLogService("map", "MapMask save request failed: invalid DB id. db_cha_id={}, db_id={}, column_name={}",
			request.chaID, request.dbID, request.columnName);
		return FALSE;
	}

	char sql[256];
	if (_snprintf_s(sql, sizeof(sql), _TRUNCATE, "update %s set %s=? where id=?",
		_get_table(), request.columnName.c_str()) < 0)
	{
		ToLogService("map", "MapMask save request SQL build overflow. db_cha_id={}, db_id={}, column_name={}",
			request.chaID, request.dbID, request.columnName);
		return FALSE;
	}

	SQLLEN affectedRows = 0;
	if (!ExecutePreparedTextUpdateById(_db, _hdbc, sql, "MapMask save request",
		request.content, static_cast<SQLINTEGER>(request.dbID), affectedRows))
	{
		ToLogService("map", "MapMask save request execute failed. db_cha_id={}, db_id={}, column_name={}, payload_length={}",
			request.chaID, request.dbID, request.columnName, request.content.length());
		return FALSE;
	}
	if (affectedRows != 1)
	{
		ToLogService("map", "MapMask save request affected unexpected row-count. db_cha_id={}, db_id={}, column_name={}, affected_rows={}",
			request.chaID, request.dbID, request.columnName, affectedRows);
		return FALSE;
	}
	//LG("enter_map", ".\n");
	size_t queuedCount = 0;
	{
		std::lock_guard<std::mutex> lock(_SaveMapMaskMutex);
		queuedCount = _SaveMapMaskQueue.size();
	}
	ToLogService("common", "MapMask save request succeeded. db_cha_id={}, db_id={}, column_name={}, payload_length={}, waste_time={}, queue={}",
		request.chaID, request.dbID, request.columnName, request.content.length(), t.End(), queuedCount);
	return TRUE;
}

// 
void CTableMapMask::SaveAll()
{
	std::deque<SSaveRequest> pending;
	{
		std::lock_guard<std::mutex> lock(_SaveMapMaskMutex);
		pending.swap(_SaveMapMaskQueue);
	}

	ToLogService("map", "MapMask SaveAll started. queued_count={}", pending.size());
	for(std::deque<SSaveRequest>::iterator it = pending.begin(); it!=pending.end(); it++)
	{
		_ExecSaveRequest(*it);
	}
	ToLogService("map", "one-off carry out every big map save SQL,totalize[{}] piece!", pending.size());
	ToLogService("map", "MapMask SaveAll finished. queued_count=0");
}

// 
void CTableMapMask::HandleSaveList()
{
	//	yyy	add!
	//RECORDCALL( __FUNCTION__ );
	ULONGLONG dwTick = GetSteadyTickMs();
	static ULONGLONG g_dwLastSaveTick = 0;

	if( (dwTick - g_dwLastSaveTick) > 2000) // 
	{
		g_dwLastSaveTick = dwTick;

		SSaveRequest request;
		int nSize = 0;
		{
			std::lock_guard<std::mutex> lock(_SaveMapMaskMutex);
			nSize = static_cast<int>(_SaveMapMaskQueue.size());
			if(nSize > 0)
			{
				request = _SaveMapMaskQueue.front();
				_SaveMapMaskQueue.pop_front();
			}
		}
		if(nSize==0)
		{
			ToLogService("map", "MapMask HandleSaveList skipped: queue empty.");
			return;
		}

		ToLogService("map", "MapMask HandleSaveList executing queued SQL. queued_count={}", nSize);

		_ExecSaveRequest(request);

		size_t queuedCount = 0;
		{
			std::lock_guard<std::mutex> lock(_SaveMapMaskMutex);
			queuedCount = _SaveMapMaskQueue.size();
		}
		ToLogService("map", "MapMask HandleSaveList popped queued SQL. queued_count={}", queuedCount);

		// LG("", "[%d]\n", nSize - 1);
	}
	else
	{
		ToLogService("map", "MapMask HandleSaveList throttled. elapsed_ms={}", dwTick - g_dwLastSaveTick);
	}
}

bool CTableAct::Init(void)
{
	CDbScratchScope dbScratchScope;
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE, "select \
				ato_id, ato_nome, jmes, ator_ids, last_ip, disc_reason, last_leave \
				from %s \
				where 1=2", \
				_get_table()) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "Act init SQL build overflow. table={}", _get_table());
		return false;
	}
	if (strlen(g_sql) >= SQL_MAXLEN)
	{
		//FILE	*pf = fopen("log\\SQL.txt", "a+");
		FILE	*pf = fopen("log\\SQLsentence_length_slopover.txt", "a+");
		if (pf)
		{
			fprintf(pf, "%s\n\n", g_sql);
			fclose(pf);
		}
		//LG("enter_map", "SQL!\n");
		ToLogService("map", "Act init exceeded SQL_MAXLEN. table={}, sql_length={}", _get_table(), strlen(g_sql));
		return false;
	}
	short sExec =  exec_sql_direct(g_sql);
	if (!DBOK(sExec))
	{
		//MessageBox(0, "(account)", "", MB_OK);
		char buffer[255];
		if (_snprintf_s(buffer, sizeof(buffer), _TRUNCATE, RES_STRING(GM_GAMEDB_CPP_00001), "account") < 0)
		{
			ToLogService("errors", "error message format overflow: account");
		}
		ToLogService("map", "Act init execute failed. table={}, exec_result={}", _get_table(), sExec);
		MessageBox(0, buffer, RES_STRING(GM_GAMEDB_CPP_00002), MB_OK);
		return false;
	}

	ToLogService("map", "Act init succeeded. table={}", _get_table());
	return true;
}

bool CTableAct::ReadAllData(CPlayer *pPlayer, DWORD ato_id)
{
	if(!pPlayer)
	{
		ToLogService("map", "Act read all data failed: null player. act_id={}", ato_id);
		return false;
	}

	string buf[3]; 
    char param[] = "jmes, ato_nome, IMP";
	char filter[80];
	if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "ato_id=%d", ato_id) < 0)
	{
		ToLogService("map", "Act read all data filter build overflow. act_id={}", ato_id);
		return false;
	}
    int r = _get_row(buf, 3, param, filter);
	int	r1 = get_affected_rows();
	if (DBOK(r) && r1 > 0)
    {
        pPlayer->SetGMLev(Str2Int(buf[0]));
		pPlayer->SetActName(buf[1].c_str());
		pPlayer->SetIMP(Str2Int(buf[2].c_str()));
		ToLogService("map", "Act read all data succeeded. act_id={}, gm_level={}, imp={}", ato_id, pPlayer->GetGMLev(), pPlayer->GetIMP());
		return true;
    }

	ToLogService("map", "Act read all data failed. act_id={}, get_row_result={}, affected_rows={}", ato_id, r, r1);
    return false;
}

bool CTableAct::SaveIMP(CPlayer *pPlayer){
	if (!pPlayer || !pPlayer->GetMainCha())
	{
		ToLogService("map", "Act SaveIMP failed: invalid player context. has_player={}, has_main_character={}",
			pPlayer ? 1 : 0, (pPlayer && pPlayer->GetMainCha()) ? 1 : 0);
		return false;
	}
	CCharacter* pMainCha = pPlayer->GetMainCha();
	int IMP = pMainCha->GetIMP();
	int actID = pMainCha->GetID();
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE, "Update %s set IMP = %d where atorID = %d;", "character", IMP, actID) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "Act SaveIMP SQL build overflow. act_id={}, imp={}", actID, IMP);
		return false;
	}
	short l_sqlret = exec_sql_direct(g_sql);
	if (!DBOK(l_sqlret) || get_affected_rows() != 1){
		ToLogService("map", "Act SaveIMP failed. act_id={}, imp={}, exec_result={}, affected_rows={}", actID, IMP, l_sqlret, get_affected_rows());
		return false;
	}
	ToLogService("map", "Act SaveIMP succeeded. act_id={}, imp={}", actID, IMP);
	return true;
}

bool CTableAct::SaveGmLv(CPlayer *pPlayer)
{
	CDbScratchScope dbScratchScope;

	int gmLv = pPlayer->GetGMLev();
	int actID = pPlayer->GetDBActId();
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE, "Update %s set jmes = %d where ato_id = %d;", _get_table(), gmLv, actID) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "Act SaveGmLv SQL build overflow. act_id={}, gm_level={}", actID, gmLv);
		return false;
	}
	short l_sqlret = exec_sql_direct(g_sql);
	if (!DBOK(l_sqlret) || get_affected_rows() != 1){
		ToLogService("map", "Act SaveGmLv failed. act_id={}, gm_level={}, exec_result={}, affected_rows={}", actID, gmLv, l_sqlret, get_affected_rows());
		return false;
	}
	ToLogService("map", "Act SaveGmLv succeeded. act_id={}, gm_level={}", actID, gmLv);
	return true;
}

bool CTableBoat::Init(void)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTableBoat::Init requested. table={}", _get_table());
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE, "select \
				boat_id, boat_berth, boat_name, boat_boatid, boat_header, boat_body, boat_engine, boat_cannon, boat_equipment, \
				boat_bag, boat_diecount, boat_isdead, boat_ownerid, boat_createtime, boat_isdeleted, cur_endure, mx_endure, cur_supply, mx_supply, skill_state, \
				map, map_x, map_y, angle, degree, exp \
				from %s \
				where 1=2", \
				_get_table()) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "Boat init SQL build overflow. table={}", _get_table());
		return false;
	}
	if (strlen(g_sql) >= SQL_MAXLEN)
	{
		//FILE	*pf = fopen("log\\SQL.txt", "a+");
		FILE	*pf = fopen("log\\SQLsentence_length_slopover.txt", "a+");
		if (pf)
		{
			fprintf(pf, "%s\n\n", g_sql);
			fclose(pf);
		}
		//LG("enter_map", "SQL!\n");
		ToLogService("map", "Boat init exceeded SQL_MAXLEN. table={}, sql_length={}", _get_table(), strlen(g_sql));
		return false;
	}
	short sExec =  exec_sql_direct(g_sql);
	if (!DBOK(sExec))
	{
		//MessageBox(0, "(boat)", "", MB_OK);
		char buffer[255];
		if (_snprintf_s(buffer, sizeof(buffer), _TRUNCATE, RES_STRING(GM_GAMEDB_CPP_00001), "boat") < 0)
		{
			ToLogService("errors", "error message format overflow: boat");
		}
		ToLogService("map", "Boat init execute failed. table={}, exec_result={}", _get_table(), sExec);
		MessageBox(0, buffer, RES_STRING(GM_GAMEDB_CPP_00002), MB_OK);
		return false;
	}

	ToLogService("map", "Boat init succeeded. table={}", _get_table());
	return true;
}

BOOL CTableBoat::Create( DWORD& dwBoatID, const BOAT_DATA& Data )
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTableBoat::Create requested. owner_id={}, boat_name={}", Data.dwOwnerID, Data.szName);
	string	strKitbag = "";
	KitbagStringConv(Data.sCapacity, strKitbag);
	char szTime[128] = "";
	SYSTEMTIME SysTime;
	GetLocalTime( &SysTime );
	if (_snprintf_s(szTime, sizeof(szTime), _TRUNCATE, "%d-%d-%d %d:%d:%d",
		SysTime.wYear, SysTime.wMonth, SysTime.wDay, SysTime.wHour, SysTime.wMinute, SysTime.wSecond) < 0)
	{
		ToLogService("map", "Boat create timestamp format overflow. owner_id={}, boat_name={}", Data.dwOwnerID, Data.szName);
		return FALSE;
	}

	const std::string escapedBoatName = EscapeSqlLiteral(Data.szName);
	const std::string escapedBoatBag = EscapeSqlLiteral(strKitbag.c_str());
	const std::string escapedCreateTime = EscapeSqlLiteral(szTime);
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE,
		"insert %s (boat_name, boat_berth, boat_boatid, boat_header, boat_body, "
		"boat_engine, boat_cannon, boat_equipment, boat_bag, boat_diecount, "
		"boat_isdead, boat_ownerid, boat_createtime, boat_isdeleted) output inserted.boat_id "
		"values( '%s', %d, %d, %d, %d, %d, %d, %d, '%s', %d, %d, %d, '%s', %d ) ",
		_get_table(),
		escapedBoatName.c_str(), Data.sBerth, Data.sBoat, Data.sHeader, Data.sBody,
		Data.sEngine, Data.sCannon, Data.sEquipment, escapedBoatBag.c_str(), 0, 0, Data.dwOwnerID, escapedCreateTime.c_str(), 0) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "Boat create SQL build overflow. owner_id={}, boat_name={}", Data.dwOwnerID, Data.szName);
		return FALSE;
	}

	if (strlen(g_sql) >= SQL_MAXLEN)
	{
		//FILE	*pf = fopen("log\\SQL.txt", "a+");
		FILE	*pf = fopen("log\\SQLsentence_length_slopover.txt", "a+");
		if (pf)
		{
			fprintf(pf, "%s\n\n", g_sql);
			fclose(pf);
		}
		//LG("enter_map", "SQL!\n");
		ToLogService("map", "Boat create exceeded SQL_MAXLEN. owner_id={}, boat_name={}, sql_length={}", Data.dwOwnerID, Data.szName, strlen(g_sql));
		return FALSE;
	}
	long boatID = 0;
	if (TryExecuteInsertReturningLong(_db, _hdbc, g_sql, boatID, "Boat create"))
	{
		dwBoatID = static_cast<DWORD>(boatID);
		ToLogService("map", "Boat create succeeded. owner_id={}, boat_name={}, boat_id={}", Data.dwOwnerID, Data.szName, dwBoatID);
		return TRUE;
	}

	ToLogService("map", "Boat create execute failed. owner_id={}, boat_name={}", Data.dwOwnerID, Data.szName);
	return FALSE;
}

BOOL CTableBoat::GetBoat( CCharacter& Boat, DWORD dwExpectedOwnerID, std::string* pSkillState )
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTableBoat::GetBoat requested. boat_dbid={}, expected_owner_id={}, boat_name={}",
		static_cast<DWORD>(Boat.getAttr( ATTR_BOAT_DBID )), dwExpectedOwnerID, Boat.GetName());
	DWORD dwBoatID = (DWORD)Boat.getAttr( ATTR_BOAT_DBID );
	if (dwBoatID == 0 || dwExpectedOwnerID == 0)
	{
		ToLogService("map", "GetBoat rejected invalid identity. boat_id={}, expected_owner_id={}", dwBoatID, dwExpectedOwnerID);
		return FALSE;
	}
	BOAT_DATA Data;
	memset( &Data, 0, sizeof(BOAT_DATA) );
	int nIndex = 0;
	char param[] = "boat_name, boat_boatid, boat_berth, boat_header, boat_body, \
					boat_engine, boat_cannon, boat_equipment, boat_diecount, boat_isdead, \
					boat_ownerid, boat_isdeleted, \
					cur_endure, mx_endure, cur_supply, mx_supply, skill_state, \
					map, map_x, map_y, angle, degree, exp";
	char filter[80]; 
	if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "boat_id=%d", dwBoatID) < 0)
	{
		ToLogService("map", "GetBoat filter build overflow. boat_id={}", dwBoatID);
		return FALSE;
	}
	int r = _get_row3( g_buf, g_cnCol, param, filter );
	int	r1 = get_affected_rows();
	if (DBOK(r) && r1 == 1)
	{
		// 		
		strncpy_s( Data.szName, sizeof(Data.szName), g_buf[nIndex++].c_str(), _TRUNCATE );
		Data.sBoat = (USHORT)Str2Int(g_buf[nIndex++]);
		Data.sBerth = (USHORT)Str2Int(g_buf[nIndex++]);
		Data.sHeader = (USHORT)Str2Int(g_buf[nIndex++]);
		Data.sBody = (USHORT)Str2Int(g_buf[nIndex++]);
		Data.sEngine = (USHORT)Str2Int(g_buf[nIndex++]);
		Data.sCannon = (USHORT)Str2Int(g_buf[nIndex++]);
		Data.sEquipment = (USHORT)Str2Int(g_buf[nIndex++]);
		USHORT sDieCount = (USHORT)Str2Int(g_buf[nIndex++]);
		BYTE byIsDead = (BYTE)Str2Int(g_buf[nIndex++]);
		int parsedOwnerID = 0;
		if (!TryParseSqlIntLiteral(g_buf[nIndex++].c_str(), parsedOwnerID) || parsedOwnerID <= 0)
		{
			ToLogService("map", "GetBoat rejected malformed owner id. boat_id={}, raw_owner_id={}", dwBoatID, g_buf[nIndex - 1]);
			return FALSE;
		}
		DWORD dwOwnerID = static_cast<DWORD>(parsedOwnerID);
		int parsedDeleted = 0;
		if (!TryParseSqlIntLiteral(g_buf[nIndex++].c_str(), parsedDeleted) || parsedDeleted < 0 || parsedDeleted > UCHAR_MAX)
		{
			ToLogService("map", "GetBoat rejected malformed delete flag. boat_id={}, raw_isdeleted={}", dwBoatID, g_buf[nIndex - 1]);
			return FALSE;
		}
		BYTE byIsDeleted = static_cast<BYTE>(parsedDeleted);

		if( dwOwnerID != dwExpectedOwnerID )
		{
			ToLogService("errors", LogLevel::Error, "boat({})ID[0x{:X}]owner ID[0x{:X}]does not match expected owner ID[0x{:X}] for character ({}).",
				Data.szName, dwBoatID, dwOwnerID, dwExpectedOwnerID, Boat.GetName());
			ToLogService("map", "GetBoat rejected owner mismatch. boat_id={}, db_owner_id={}, expected_owner_id={}, boat_name={}, character_name={}",
				dwBoatID, dwOwnerID, dwExpectedOwnerID, Data.szName, Boat.GetName());
			Boat.SystemNotice( RES_STRING(GM_GAMEDB_CPP_00020), Boat.GetName());
			return FALSE;
		}

		if( byIsDeleted == 1 )
		{
			ToLogService("errors", LogLevel::Error, "boat({})ID[0x{:X}]owner ID[0x{:X}]had delete,is not fall short of the currently character ({}) captain prove data.",
				Data.szName, dwBoatID, dwOwnerID,
				Boat.GetName() );
			ToLogService("map", "GetBoat rejected deleted boat. boat_id={}, owner_id={}, boat_name={}, character_name={}", dwBoatID, dwOwnerID, Data.szName, Boat.GetName());
			//Boat.SystemNotice( "%s!!", Boat.GetName());
			Boat.SystemNotice( RES_STRING(GM_GAMEDB_CPP_00020), Boat.GetName());
			return FALSE;
		}

		Boat.SetName( Data.szName );
		Boat.setAttr( ATTR_BOAT_BERTH, Data.sBerth, 1 );
		Boat.setAttr( ATTR_BOAT_SHIP, Data.sBoat, 1 );
		Boat.setAttr( ATTR_BOAT_HEADER, Data.sHeader, 1 );
		Boat.setAttr( ATTR_BOAT_BODY, Data.sBody, 1 );
		Boat.setAttr( ATTR_BOAT_ENGINE, Data.sEngine, 1 );
		Boat.setAttr( ATTR_BOAT_CANNON, Data.sCannon, 1 );
		Boat.setAttr( ATTR_BOAT_PART, Data.sEquipment, 1 );
		Boat.setAttr( ATTR_BOAT_DIECOUNT, sDieCount, 1 );
		Boat.setAttr( ATTR_BOAT_ISDEAD, byIsDead, 1 );
		
		// 
		Boat.setAttr(ATTR_HP, Str2Int(g_buf[nIndex++]), 1);
		Boat.setAttr(ATTR_BMXHP, Str2Int(g_buf[nIndex++]), 1);
		Boat.setAttr(ATTR_SP, Str2Int(g_buf[nIndex++]), 1);
		Boat.setAttr(ATTR_BMXSP, Str2Int(g_buf[nIndex++]), 1);
		if (pSkillState)
		{
			*pSkillState = g_buf[nIndex++];
		}
		else
		{
			SetChaStateScratch(EChaStateScratchSlot::Boat, g_buf[nIndex++]);
		}
		// 
		Boat.SetBirthMap(g_buf[nIndex++].c_str());
		long lPosX = Str2Int(g_buf[nIndex++]);
		long lPosY = Str2Int(g_buf[nIndex++]);
		Boat.SetPos(lPosX, lPosY);
		Boat.SetAngle(Str2Int(g_buf[nIndex++]));
		// 
		Boat.setAttr(ATTR_LV, Str2Int(g_buf[nIndex++]), 1);
		long long boatExp = 0;
		if (!TryParseSqlLongLongLiteral(g_buf[nIndex++].c_str(), boatExp) || boatExp < INT_MIN || boatExp > INT_MAX)
		{
			ToLogService("map", "GetBoat failed: invalid boat exp literal. boat_id={}, raw_exp={}", dwBoatID, g_buf[nIndex - 1]);
			return FALSE;
		}
		Boat.setAttr(ATTR_CEXP, static_cast<LONG32>(boatExp), 1);

	}
	else
	{
		ToLogService("map", "GetBoat failed. boat_id={}, get_row_result={}, affected_rows={}, filter={}", dwBoatID, r, r1, filter);
		return FALSE;
	}

	if (!ReadCabin(Boat))
	{
		ToLogService("map", "GetBoat failed: ReadCabin rejected boat_id={}, boat_name={}", dwBoatID, Boat.GetName());
		return FALSE;
	}

    //  ,
    SItemGrid	*pGridCont = NULL;
    CItemRecord *pItem = NULL;
    Short sPos = 0;
	for(int i = static_cast<int>(Boat.m_CKitbag.GetUseGridNum()) - 1; i >= 0; --i)
	{
		pGridCont = Boat.m_CKitbag.GetGridContByNum(i);
        if(pGridCont)
        {
            pItem = GetItemRecordInfo( pGridCont->sID );
            if(pItem)
            {
                if(enumITEM_PICKTO_KITBAG == pItem->chPickTo)
                {
                    sPos = Boat.m_CKitbag.GetPosIDByNum(i);
                    ToLogService("common", "Character {} Remove {}.", Boat.GetName(), pItem->szName);
                    const Short popResult = Boat.m_CKitbag.Pop(pGridCont, sPos);
                    if (popResult != enumKBACT_SUCCESS)
                    {
	                    ToLogService("map", "GetBoat failed: removable cabin item pop rejected. boat_id={}, item_id={}, item_name={}, pos={}, result={}",
		                    dwBoatID, pGridCont->sID, pItem->szName, sPos, popResult);
	                    return FALSE;
                    }
                }
            }
        }
	}

	ToLogService("map", "GetBoat succeeded. boat_id={}, boat_name={}, used_grid_count={}", dwBoatID, Boat.GetName(), Boat.m_CKitbag.GetUseGridNum());
	return TRUE;
}


BOOL CTableBoat::SaveBoatTempData( DWORD dwBoatID, DWORD dwOwnerID, BYTE byIsDeleted )
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTableBoat::SaveBoatTempData(id,owner,deleted) requested. boat_id={}, owner_id={}, deleted={}", dwBoatID, dwOwnerID, byIsDeleted);
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE,
		"update %s set boat_ownerid=%u, boat_isdeleted=%d where boat_id=%u",
		_get_table(), dwOwnerID, byIsDeleted, dwBoatID) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "SaveBoatTempData(id,owner,deleted) SQL build overflow. boat_id={}, owner_id={}, deleted={}", dwBoatID, dwOwnerID, byIsDeleted);
		return FALSE;
	}

	if (strlen(g_sql) >= SQL_MAXLEN)
	{
		//FILE	*pf = fopen("log\\SQL.txt", "a+");
		FILE	*pf = fopen("log\\SQLsentence_length_slopover.txt", "a+");
		if (pf)
		{
			fprintf(pf, "%s\n\n", g_sql);
			fclose(pf);
		}
		//LG("enter_map", "SQL!\n");
		ToLogService("map", "SaveBoatTempData(id,owner,deleted) exceeded SQL_MAXLEN. boat_id={}, owner_id={}, deleted={}, sql_length={}", dwBoatID, dwOwnerID, byIsDeleted, strlen(g_sql));
		return FALSE;
	}
	short sExec = exec_sql_direct( g_sql );
	if (!DBOK(sExec))
	{
		ToLogService("map", "SaveBoatTempData(id,owner,deleted) execute failed. boat_id={}, owner_id={}, deleted={}, exec_result={}", dwBoatID, dwOwnerID, byIsDeleted, sExec);
		return FALSE;
	}
	if (DBNODATA(sExec))
	{
		ToLogService("map", "SaveBoatTempData(id,owner,deleted) returned DBNODATA. boat_id={}, owner_id={}, deleted={}", dwBoatID, dwOwnerID, byIsDeleted);
		return FALSE;
	}

	if (get_affected_rows() != 1)
	{
		ToLogService("map", "SaveBoatTempData(id,owner,deleted) affected unexpected row-count. boat_id={}, owner_id={}, deleted={}, affected_rows={}", dwBoatID, dwOwnerID, byIsDeleted, get_affected_rows());
		return FALSE;
	}

	ToLogService("map", "SaveBoatTempData(id,owner,deleted) succeeded. boat_id={}, owner_id={}, deleted={}", dwBoatID, dwOwnerID, byIsDeleted);
	return TRUE;
}

BOOL CTableBoat::SaveBoatDelTag( DWORD dwBoatID, BYTE byIsDeleted )
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTableBoat::SaveBoatDelTag requested. boat_id={}, deleted={}", dwBoatID, byIsDeleted);
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE,
		"update %s set boat_isdeleted=%d where boat_id=%u",
		_get_table(), byIsDeleted, dwBoatID) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "SaveBoatDelTag SQL build overflow. boat_id={}, deleted={}", dwBoatID, byIsDeleted);
		return FALSE;
	}

	if (strlen(g_sql) >= SQL_MAXLEN)
	{
		//FILE	*pf = fopen("log\\SQL.txt", "a+");
		FILE	*pf = fopen("log\\SQLsentence_length_slopover.txt", "a+");
		if (pf)
		{
			fprintf(pf, "%s\n\n", g_sql);
			fclose(pf);
		}
		//LG("enter_map", "SQL!\n");
		ToLogService("map", "SaveBoatDelTag exceeded SQL_MAXLEN. boat_id={}, deleted={}, sql_length={}", dwBoatID, byIsDeleted, strlen(g_sql));
		return FALSE;
	}
	short sExec = exec_sql_direct( g_sql );
	if (!DBOK(sExec))
	{
		ToLogService("map", "SaveBoatDelTag execute failed. boat_id={}, deleted={}, exec_result={}", dwBoatID, byIsDeleted, sExec);
		return FALSE;
	}
	if (DBNODATA(sExec))
	{
		ToLogService("map", "SaveBoatDelTag returned DBNODATA. boat_id={}, deleted={}", dwBoatID, byIsDeleted);
		return FALSE;
	}

	if (get_affected_rows() != 1)
	{
		ToLogService("map", "SaveBoatDelTag affected unexpected row-count. boat_id={}, deleted={}, affected_rows={}", dwBoatID, byIsDeleted, get_affected_rows());
		return FALSE;
	}

	ToLogService("map", "SaveBoatDelTag succeeded. boat_id={}, deleted={}", dwBoatID, byIsDeleted);
	return TRUE;
}

BOOL CTableBoat::SaveBoatTempData( CCharacter& Boat, BYTE byIsDeleted )
{
	CDbScratchScope dbScratchScope;
	DWORD dwBoatID = (DWORD)Boat.getAttr( ATTR_BOAT_DBID );
	USHORT sDieCount = (USHORT)Boat.getAttr( ATTR_BOAT_DIECOUNT );
	BYTE byIsDead = (BYTE)Boat.getAttr( ATTR_BOAT_ISDEAD );
	CPlayer* pOwner = Boat.GetPlayer();
	if (!pOwner)
	{
		ToLogService("map", "SaveBoatTempData(character) failed: boat owner player is null. boat_id={}, deleted={}", dwBoatID, byIsDeleted);
		return FALSE;
	}
	DWORD dwOwnerID = pOwner->GetDBChaId();

	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE,
		"update %s set boat_diecount=%d, boat_isdead=%d , boat_ownerid=%u, boat_isdeleted=%d where boat_id=%u",
		_get_table(), sDieCount, byIsDead, dwOwnerID, byIsDeleted, dwBoatID) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "SaveBoatTempData(character) SQL build overflow. boat_id={}, owner_id={}, deleted={}", dwBoatID, dwOwnerID, byIsDeleted);
		return FALSE;
	}

	if (strlen(g_sql) >= SQL_MAXLEN)
	{
		//FILE	*pf = fopen("log\\SQL.txt", "a+");
		FILE	*pf = fopen("log\\SQLsentence_length_slopover.txt", "a+");
		if (pf)
		{
			fprintf(pf, "%s\n\n", g_sql);
			fclose(pf);
		}
		//LG("enter_map", "SQL!\n");
		ToLogService("map", "SaveBoatTempData(character) exceeded SQL_MAXLEN. boat_id={}, owner_id={}, deleted={}, sql_length={}", dwBoatID, dwOwnerID, byIsDeleted, strlen(g_sql));
		return FALSE;
	}
	short sExec = exec_sql_direct( g_sql );
	if (!DBOK(sExec))
	{
		ToLogService("map", "SaveBoatTempData(character) execute failed. boat_id={}, owner_id={}, deleted={}, exec_result={}", dwBoatID, dwOwnerID, byIsDeleted, sExec);
		return FALSE;
	}
	if (DBNODATA(sExec))
	{
		ToLogService("map", "SaveBoatTempData(character) returned DBNODATA. boat_id={}, owner_id={}, deleted={}", dwBoatID, dwOwnerID, byIsDeleted);
		return FALSE;
	}

	if (get_affected_rows() != 1)
	{
		ToLogService("map", "SaveBoatTempData(character) affected unexpected row-count. boat_id={}, owner_id={}, deleted={}, affected_rows={}", dwBoatID, dwOwnerID, byIsDeleted, get_affected_rows());
		return FALSE;
	}

	ToLogService("map", "SaveBoatTempData(character) succeeded. boat_id={}, owner_id={}, deleted={}", dwBoatID, dwOwnerID, byIsDeleted);
	return TRUE;
}

BOOL CTableBoat::SaveBoat( CCharacter& Boat, char chSaveType )
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTableBoat::SaveBoat requested. boat_dbid={}, save_type={}", static_cast<DWORD>(Boat.getAttr( ATTR_BOAT_DBID )), static_cast<int>(chSaveType));
	//LG("enter_map", " %s (%s).\n", Boat.GetLogName(), Boat.GetPlyMainCha()->GetLogName());
	DWORD dwBoatID = (DWORD)Boat.getAttr( ATTR_BOAT_DBID );
	USHORT sBerthID = (USHORT)Boat.getAttr( ATTR_BOAT_BERTH );
	CCharacter* pBoatMainCha = Boat.GetPlyMainCha();
	CCharacter* pBoatCtrlCha = Boat.GetPlyCtrlCha();
	const char* boatMainLogName = pBoatMainCha ? pBoatMainCha->GetLogName() : "<null>";
	ToLogService("map", "SaveBoat started. boat_id={}, save_type={}", dwBoatID, static_cast<int>(chSaveType));
	char skillState[defSSTATE_DATE_STRING_LIN] = {};
	if (chSaveType == enumSAVE_TYPE_OFFLINE) // 
		skillState[0] = '\0';
	else // 
	{
		if (!SStateData2String(&Boat, skillState, defSSTATE_DATE_STRING_LIN, chSaveType))
		{
			//LG("enter_map", " %s (%s).\n", Boat.GetLogName(), Boat.GetPlyMainCha()->GetLogName());
			ToLogService("map", "boat {} ({})organize state data failed.", Boat.GetLogName(), boatMainLogName);
			return false;
		}
	}
	g_kitbag[0] = '\0';
	if (!KitbagData2String( &Boat.m_CKitbag, g_kitbag, defKITBAG_DATA_STRING_LEN ))
	{
		ToLogService("map", "SaveBoat failed: boat cabin serialization rejected. boat_id={}, boat_name={}, save_type={}",
			dwBoatID, Boat.GetLogName(), static_cast<int>(chSaveType));
		return false;
	}
	//LG("enter_map", ".\n");

	bool bWithPos = false;
	if (!pBoatCtrlCha)
	{
		ToLogService("map", "SaveBoat rejected because control character is null. boat_id={}, boat_name={}, owner_name={}, save_type={}",
			dwBoatID, Boat.GetLogName(), boatMainLogName, static_cast<int>(chSaveType));
		return false;
	}
	if (pBoatCtrlCha->GetSubMap())
		bWithPos = pBoatCtrlCha->GetSubMap()->CanSavePos();
	const std::string skillStateText = skillState;
	const std::string boatBagText = g_kitbag;
	const char* birthMap = Boat.GetBirthMap();
	const std::string birthMapText = birthMap ? birthMap : "";
	const DWORD ownerID = (Boat.GetPlayer()) ? Boat.GetPlayer()->GetDBChaId() : 0;
	char sql[1024] = {};
	if (bWithPos)
	{
		ToLogService("map", "SaveBoat using position-aware SQL branch. boat_id={}, save_type={}", dwBoatID, static_cast<int>(chSaveType));
		if (_snprintf_s(sql, sizeof(sql), _TRUNCATE,
			"update %s set boat_berth=?, boat_ownerid=?, cur_endure=?, mx_endure=?, cur_supply=?, mx_supply=?, skill_state=?, "
			"map=?, map_x=?, map_y=?, angle=?, degree=?, exp=?, boat_bag=? "
			"where boat_id=?",
			_get_table()) < 0)
		{
			ToLogService("map", "SaveBoat SQL statement build overflow (with position). boat_id={}, save_type={}", dwBoatID, static_cast<int>(chSaveType));
			return false;
		}
	}
	else
	{
		ToLogService("map", "SaveBoat using position-free SQL branch. boat_id={}, save_type={}", dwBoatID, static_cast<int>(chSaveType));
		if (_snprintf_s(sql, sizeof(sql), _TRUNCATE,
			"update %s set boat_berth=?, boat_ownerid=?, cur_endure=?, mx_endure=?, cur_supply=?, mx_supply=?, skill_state=?, "
			"degree=?, exp=?, boat_bag=? "
			"where boat_id=?",
			_get_table()) < 0)
		{
			ToLogService("map", "SaveBoat SQL statement build overflow (without position). boat_id={}, save_type={}", dwBoatID, static_cast<int>(chSaveType));
			return false;
		}
	}

	SQLLEN affectedRows = 0;
	const bool executed = ExecutePreparedNonQuery(_db, _hdbc, sql, "SaveBoat",
		[&](OdbcParamBinder& binder) {
			bool ok = binder.BindInt(static_cast<SQLINTEGER>(sBerthID), "SaveBoat") &&
				binder.BindInt(static_cast<SQLINTEGER>(ownerID), "SaveBoat") &&
				binder.BindInt(static_cast<SQLINTEGER>(Boat.getAttr(ATTR_HP)), "SaveBoat") &&
				binder.BindInt(static_cast<SQLINTEGER>(Boat.getAttr(ATTR_BMXHP)), "SaveBoat") &&
				binder.BindInt(static_cast<SQLINTEGER>(Boat.getAttr(ATTR_SP)), "SaveBoat") &&
				binder.BindInt(static_cast<SQLINTEGER>(Boat.getAttr(ATTR_BMXSP)), "SaveBoat") &&
				binder.BindText(skillStateText, "SaveBoat");
			if (bWithPos)
			{
				ok = ok &&
					binder.BindText(birthMapText, "SaveBoat") &&
					binder.BindInt(static_cast<SQLINTEGER>(Boat.GetPos().x), "SaveBoat") &&
					binder.BindInt(static_cast<SQLINTEGER>(Boat.GetPos().y), "SaveBoat") &&
					binder.BindInt(static_cast<SQLINTEGER>(Boat.GetAngle()), "SaveBoat");
			}
			return ok &&
				binder.BindInt(static_cast<SQLINTEGER>(Boat.getAttr(ATTR_LV)), "SaveBoat") &&
				binder.BindBigInt(static_cast<SQLBIGINT>(Boat.getAttr(ATTR_CEXP)), "SaveBoat") &&
				binder.BindText(boatBagText, "SaveBoat") &&
				binder.BindInt(static_cast<SQLINTEGER>(dwBoatID), "SaveBoat");
		},
		affectedRows);
	if (!executed)
	{
		//LG("enter_map", " %s (%s).\n", Boat.GetLogName(), Boat.GetPlyMainCha()->GetLogName());
		ToLogService("map", "SaveBoat execute failed. boat_id={}, boat_name={}, player_name={}, save_type={}, payload_length={}",
			dwBoatID, Boat.GetLogName(), boatMainLogName, static_cast<int>(chSaveType), skillStateText.size() + boatBagText.size() + birthMapText.size());
		return false;
	}
	if (affectedRows == 0)
	{
		//LG("enter_map", "%u!\n", dwBoatID);
		ToLogService("map", "SaveBoat returned DBNODATA. boat_id={}, boat_name={}, save_type={}",
			dwBoatID, Boat.GetLogName(), static_cast<int>(chSaveType));
		return false;
	}
	if (affectedRows != 1)
	{
		ToLogService("map", "SaveBoat affected unexpected row-count. boat_id={}, boat_name={}, player_name={}, save_type={}, affected_rows={}",
			dwBoatID, Boat.GetLogName(), boatMainLogName, static_cast<int>(chSaveType), static_cast<long long>(affectedRows));
		return false;
	}
	//LG("enter_map", ".\n");

	//if (!SaveCabin(Boat, chSaveType))
	//	return false;

	//LG("enter_map", " %s (%s).\n", Boat.GetLogName(), Boat.GetPlyMainCha()->GetLogName());
	ToLogService("map", "SaveBoat succeeded. boat_id={}, boat_name={}, player_name={}, save_type={}",
		dwBoatID, Boat.GetLogName(), boatMainLogName, static_cast<int>(chSaveType));

	return true;
}

bool CTableBoat::SaveAllData(CPlayer *pPlayer, char chSaveType)
{
	if (!pPlayer)
	{
		ToLogService("map", "SaveAllBoatData failed: null player. save_type={}", static_cast<int>(chSaveType));
		return false;
	}
	CCharacter* pMainCha = pPlayer->GetMainCha();
	if (!pMainCha)
	{
		ToLogService("map", "SaveAllBoatData failed: main character is null. player_id={}, save_type={}",
			pPlayer->GetDBChaId(), static_cast<int>(chSaveType));
		return false;
	}
	CCharacter	*pCBoat;
	for (BYTE i = 0; i < pPlayer->GetNumBoat(); i++)
	{
		pCBoat = pPlayer->GetBoat(i);
		if (!pCBoat)
		{
			ToLogService("map", "SaveAllBoatData skipped empty boat slot. player_name={}, slot={}, save_type={}", pMainCha->GetLogName(), i, static_cast<int>(chSaveType));
			continue;
		}
		ToLogService("map", "SaveAllBoatData saving boat slot. player_name={}, slot={}, boat_id={}, save_type={}",
			pMainCha->GetLogName(), i, pCBoat->getAttr(ATTR_BOAT_DBID), static_cast<int>(chSaveType));
		if (!SaveBoat(*pCBoat, chSaveType))
		{
			ToLogService("map", "SaveAllBoatData failed on boat slot. player_name={}, slot={}, boat_id={}, save_type={}",
				pMainCha->GetLogName(), i, pCBoat->getAttr(ATTR_BOAT_DBID), static_cast<int>(chSaveType));
			return false;
		}
	}
	//LG("enter_map", ".\n");
	ToLogService("map", "SaveAllBoatData succeeded. player_name={}, boat_count={}, save_type={}",
		pMainCha->GetLogName(), pPlayer->GetNumBoat(), static_cast<int>(chSaveType));

	return true;
}

bool CTableBoat::SaveCabin(CCharacter& Boat, char chSaveType)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CTableBoat::SaveCabin requested. boat_dbid={}, save_type={}", static_cast<DWORD>(Boat.getAttr( ATTR_BOAT_DBID )), static_cast<int>(chSaveType));
	DWORD dwBoatID = (DWORD)Boat.getAttr( ATTR_BOAT_DBID );
	CCharacter* pBoatMainCha = Boat.GetPlyMainCha();
	const char* boatMainLogName = pBoatMainCha ? pBoatMainCha->GetLogName() : "<null>";
	int kb_capacity = Boat.m_CKitbag.GetCapacity();
	g_kitbag[0] = '\0';
	if (!KitbagData2String( &Boat.m_CKitbag, g_kitbag, defKITBAG_DATA_STRING_LEN ))
	{
		ToLogService("map", "SaveCabin failed: boat cabin serialization rejected. boat_id={}, boat_name={}, save_type={}",
			dwBoatID, Boat.GetLogName(), static_cast<int>(chSaveType));
		return false;
	}
	ToLogService("map", "SaveCabin prepared cabin snapshot. boat_id={}, boat_name={}, capacity={}, bag_length={}, save_type={}",
		dwBoatID, Boat.GetLogName(), kb_capacity, strlen(g_kitbag), static_cast<int>(chSaveType));
	const std::string boatBagText = g_kitbag;

	char sql[512] = {};
	if (_snprintf_s(sql, sizeof(sql), _TRUNCATE, "update %s set boat_bag=? where boat_id=?",
		_get_table()) < 0)
	{
		ToLogService("map", "SaveCabin SQL statement build overflow. boat_id={}, boat_name={}, save_type={}", dwBoatID, Boat.GetLogName(), static_cast<int>(chSaveType));
		return false;
	}

	SQLLEN affectedRows = 0;
	const bool executed = ExecutePreparedNonQuery(_db, _hdbc, sql, "SaveCabin",
		[&](OdbcParamBinder& binder) {
			return binder.BindText(boatBagText, "SaveCabin") &&
				binder.BindInt(static_cast<SQLINTEGER>(dwBoatID), "SaveCabin");
		},
		affectedRows);
	if (!executed)
	{
		//LG("enter_map", " %s (%s).\n", Boat.GetLogName(), Boat.GetPlyMainCha()->GetLogName());
		ToLogService("map", "SaveCabin execute failed. boat_id={}, boat_name={}, player_name={}, save_type={}, payload_length={}",
			dwBoatID, Boat.GetLogName(), boatMainLogName, static_cast<int>(chSaveType), boatBagText.size());
		return false;
	}
	if (affectedRows == 0)
	{
		//LG("enter_map", "%u!\n", dwBoatID);
		ToLogService("map", "SaveCabin returned DBNODATA. boat_id={}, boat_name={}, save_type={}",
			dwBoatID, Boat.GetLogName(), static_cast<int>(chSaveType));
		return false;
	}
	if (affectedRows != 1)
	{
		ToLogService("map", "SaveCabin affected unexpected row-count. boat_id={}, boat_name={}, player_name={}, save_type={}, affected_rows={}",
			dwBoatID, Boat.GetLogName(), boatMainLogName, static_cast<int>(chSaveType), static_cast<long long>(affectedRows));
		return false;
	}
	//LG("enter_map", " %s (%s).\n", Boat.GetLogName(), Boat.GetPlyMainCha()->GetLogName());
	ToLogService("map", "SaveCabin succeeded. boat_id={}, boat_name={}, player_name={}, save_type={}",
		dwBoatID, Boat.GetLogName(), boatMainLogName, static_cast<int>(chSaveType));

	return true;
}

bool CTableBoat::SaveAllCabin(CPlayer *pPlayer, char chSaveType)
{
	ToLogService("map", "CTableBoat::SaveAllCabin requested. has_player={}, save_type={}", pPlayer ? 1 : 0, static_cast<int>(chSaveType));
	if (!pPlayer)
	{
		ToLogService("map", "SaveAllCabin failed: null player. save_type={}", static_cast<int>(chSaveType));
		return false;
	}
	CCharacter* pMainCha = pPlayer->GetMainCha();
	if (!pMainCha)
	{
		ToLogService("map", "SaveAllCabin failed: main character is null. player_id={}, save_type={}",
			pPlayer->GetDBChaId(), static_cast<int>(chSaveType));
		return false;
	}
	CCharacter	*pCBoat;
	for (BYTE i = 0; i < pPlayer->GetNumBoat(); i++)
	{
		pCBoat = pPlayer->GetBoat(i);
		if (!pCBoat)
		{
			ToLogService("map", "SaveAllCabin skipped empty boat slot. player_name={}, slot={}, save_type={}", pMainCha->GetLogName(), i, static_cast<int>(chSaveType));
			continue;
		}
		ToLogService("map", "SaveAllCabin saving boat slot. player_name={}, slot={}, boat_id={}, save_type={}",
			pMainCha->GetLogName(), i, pCBoat->getAttr(ATTR_BOAT_DBID), static_cast<int>(chSaveType));
		if (!SaveCabin(*pCBoat, chSaveType))
		{
			ToLogService("map", "SaveAllCabin failed on boat slot. player_name={}, slot={}, boat_id={}, save_type={}",
				pMainCha->GetLogName(), i, pCBoat->getAttr(ATTR_BOAT_DBID), static_cast<int>(chSaveType));
			return false;
		}
	}

	ToLogService("map", "SaveAllCabin succeeded. player_name={}, boat_count={}, save_type={}",
		pMainCha->GetLogName(), pPlayer->GetNumBoat(), static_cast<int>(chSaveType));
	return true;
}

bool CTableBoat::ReadCabin(CCharacter& Boat) // 
{
	ToLogService("map", "CTableBoat::ReadCabin requested. boat_dbid={}, boat_name={}", static_cast<DWORD>(Boat.getAttr( ATTR_BOAT_DBID )), Boat.GetLogName());
	CCharacter* pBoatMainCha = Boat.GetPlyMainCha();
	const char* boatMainLogName = pBoatMainCha ? pBoatMainCha->GetLogName() : "<null>";
	DWORD dwBoatID = (DWORD)Boat.getAttr( ATTR_BOAT_DBID );
	int nIndex = 0;
	char param[] = "boat_bag";
	char filter[80]; 
	if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "boat_id=%d", dwBoatID) < 0)
	{
		ToLogService("map", "ReadCabin filter build overflow. boat_id={}, boat_name={}", dwBoatID, Boat.GetLogName());
		return false;
	}
	int r = _get_row3( g_buf, g_cnCol, param, filter );
	int	r1 = get_affected_rows();
	if (DBOK(r) && r1 == 1)
	{
		if (g_buf[nIndex].empty())
		{
			ToLogService("map", "ReadCabin rejected empty payload. boat_id={}, boat_name={}", dwBoatID, Boat.GetLogName());
			return false;
		}
		ToLogService("map", "ReadCabin fetched payload. boat_id={}, boat_name={}, payload_length={}", dwBoatID, Boat.GetLogName(), g_buf[nIndex].size());
		//LG("enter_map", " %u (%s, %s) %s.\n", dwBoatID, Boat.GetLogName(), Boat.GetPlyMainCha()->GetLogName(), g_buf[nIndex].c_str());
		if (!Boat.String2KitbagData(g_buf[nIndex++]))
		{
			//LG("enter_map", ".\n");
			ToLogService("map", "ReadCabin checksum validation failed. boat_id={}, boat_name={}", dwBoatID, Boat.GetLogName());
			//LG("", "%sboat_id %u.\n", Boat.GetLogName(), Boat.getAttr( ATTR_BOAT_DBID ));
			ToLogService("errors", LogLevel::Error, "boat ({}) cabin data (boat_id {})check sum error.", Boat.GetLogName(), Boat.getAttr( ATTR_BOAT_DBID ));
			return false;
		}

		//LG("enter_map", " %s (%s).\n", Boat.GetLogName(), Boat.GetPlyMainCha()->GetLogName());
		ToLogService("map", "ReadCabin succeeded. boat_id={}, boat_name={}, player_name={}", dwBoatID, Boat.GetLogName(), boatMainLogName);
		return true;
	}

	ToLogService("map", "ReadCabin failed. boat_id={}, boat_name={}, get_row_result={}, affected_rows={}, filter={}",
		dwBoatID, Boat.GetLogName(), r, r1, filter);
	return false;
}

BOOL CGameDB::Init()
{
	ToLogService("db", "CGameDB::Init requested.");
	m_bInitOK = FALSE;

    _connect.enable_errinfo();

	const std::string connectionString = GetGameDbConnectionString();
	ToLogService("db", "Connecting database [{}]...", MaskConnectionStringForLog(connectionString).c_str());

	string err_info;

	bool r = _connect.connect(connectionString.c_str(), err_info);
    if(!r)
    {
		MessageBox(NULL, "Database Connection Failed!", "Database Connection Error" , MB_ICONERROR | MB_OK);
		ToLogService("common", "Database Connect Failed!, ERROR REPORT[{}]", err_info.c_str() );
        return FALSE;
    }
	C_PRINT("sucess!\n");

    _tab_cha   = new CTableCha(&_connect);
	_tab_master = new CTableMaster(&_connect);
	_tab_res   = new CTableResource(&_connect);

	// Add by lark.li 20080521 begin
	_tab_setting   = new CTableLotterySetting(&_connect);
	_tab_ticket   = new CTableTicket(&_connect);
	_tab_winticket   = new CTableWinTicket(&_connect);

	_tab_amp_setting = new CTableAmphitheaterSetting(&_connect);
	_tab_amp_team = new CTableAmphitheaterTeam(&_connect);
	// End
	
	_tab_mmask = new CTableMapMask(&_connect);
	_tab_act   = new CTableAct(&_connect);
	_tab_gld   = new CTableGuild(&_connect);
	_tab_boat  = new CTableBoat(&_connect);
	_tab_log   = new CTableLog(&_connect);
	_tab_item	=	new	CTableItem(&_connect);

	// Modify by lark.li 20080521
	//if (!_tab_cha || !_tab_act || !_tab_gld || !_tab_boat || !_tab_master)
	if (!_tab_cha || !_tab_act || !_tab_gld || !_tab_boat || !_tab_master 
			|| !_tab_setting || !_tab_ticket || !_tab_winticket
			|| !_tab_amp_setting || !_tab_amp_team || !_tab_log || !_tab_item)
		return FALSE;

	//if (!_tab_cha->Init() || !_tab_act->Init() || !_tab_gld->Init() || !_tab_boat->Init() || !_tab_res->Init() || !_tab_mmask->Init() || !_tab_master->Init())
	if (!_tab_cha->Init() || !_tab_act->Init() || !_tab_gld->Init() || !_tab_boat->Init() || !_tab_res->Init() 
			|| !_tab_mmask->Init() || !_tab_master->Init() || !_tab_setting->Init() || !_tab_ticket->Init()|| !_tab_winticket->Init()
			|| !_tab_amp_setting->Init() || !_tab_amp_team->Init())
		return FALSE;

	//int issue;
	//_tab_setting->GetCurrentIssue(issue);
	//_tab_setting->AddIssue(10);
	//_tab_setting->DisuseIssue(1, enumDISUSE);
	//_tab_ticket->AddTicket(1 , "123456", 1);
	//_tab_ticket->AddTicket(1 , "12345X", 1);
	//_tab_ticket->AddTicket(1 , "12345X", 1);
	//_tab_ticket->Exchange(1 , "123456");

	if(!_tab_log)
	{
		//LG("init", "gamelog\n");
		ToLogService("common", "gamelog data list init failed");
	}
	
	m_bInitOK = TRUE;

	return TRUE;
}

bool CGameDB::ReadPlayer(CPlayer *pPlayer, DWORD atorID)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", "CGameDB::ReadPlayer requested. act_id={}, has_player={}, has_main_character={}",
		atorID, pPlayer ? 1 : 0, (pPlayer && pPlayer->GetMainCha()) ? 1 : 0);
	if (!pPlayer || !pPlayer->GetMainCha())
	{
		ToLogService("map", "ReadPlayer failed: invalid player context. act_id={}", atorID);
		return false;
	}
	ToLogService("map", "ReadPlayer started. act_id={}, player_name={}", atorID, pPlayer->GetMainCha()->GetLogName());
	if (!_tab_cha->ReadAllData(pPlayer, atorID))
	{
		ToLogService("map", "ReadPlayer failed: character table read rejected. act_id={}, player_name={}", atorID, pPlayer->GetMainCha()->GetLogName());
		return false;
	}

	long	lKbDBID = pPlayer->GetMainCha()->GetKitbagRecDBID();
    long    lkbTmpDBID = pPlayer->GetMainCha()->GetKitbagTmpRecDBID();//ID
	long	lMMaskDBID = pPlayer->GetMapMaskDBID();
	long	lBankNum = pPlayer->GetCurBankNum();
	if (!_tab_res->ReadKitbagData(pPlayer->GetMainCha()))
	{
		ToLogService("map", "ReadPlayer failed: kitbag read rejected. act_id={}, player_name={}", atorID, pPlayer->GetMainCha()->GetLogName());
		return false;
	}
	if (lKbDBID == 0)
	{
		if (!SavePlayerKBagDBID(pPlayer))
		{
			ToLogService("map", "ReadPlayer failed: initial kitbag DBID save rejected. act_id={}, player_name={}", atorID, pPlayer->GetMainCha()->GetLogName());
			return false;
		}
		ToLogService("map", "ReadPlayer initialized missing kitbag DBID. act_id={}, player_name={}", atorID, pPlayer->GetMainCha()->GetLogName());
	}

    if(!_tab_res->ReadKitbagTmpData(pPlayer->GetMainCha()))
	{
		ToLogService("map", "ReadPlayer failed: temp kitbag read rejected. act_id={}, player_name={}", atorID, pPlayer->GetMainCha()->GetLogName());
        return false;
	}
    if(lkbTmpDBID == 0)
	{
        if(!SavePlayerKBagTmpDBID(pPlayer))
		{
			ToLogService("map", "ReadPlayer failed: initial temp kitbag DBID save rejected. act_id={}, player_name={}", atorID, pPlayer->GetMainCha()->GetLogName());
            return false;
		}
		ToLogService("map", "ReadPlayer initialized missing temp kitbag DBID. act_id={}, player_name={}", atorID, pPlayer->GetMainCha()->GetLogName());
	}
	pPlayer->GetMainCha()->LogAssets(enumLASSETS_INIT);
	ToLogService("map", "ReadPlayer logged asset snapshot. act_id={}, player_name={}", atorID, pPlayer->GetMainCha()->GetLogName());

	if (!_tab_res->ReadBankData(pPlayer))
	{
		ToLogService("map", "ReadPlayer failed: bank data read rejected. act_id={}, player_name={}", atorID, pPlayer->GetMainCha()->GetLogName());
		return false;
	}
	if (lBankNum == 0)
	{
		if (!_tab_cha->SaveBankDBID(pPlayer))
		{
			ToLogService("map", "ReadPlayer failed: initial bank DBID save rejected. act_id={}, player_name={}", atorID, pPlayer->GetMainCha()->GetLogName());
			return false;
		}
		ToLogService("map", "ReadPlayer initialized missing bank DBID. act_id={}, player_name={}", atorID, pPlayer->GetMainCha()->GetLogName());
	}

	//if (g_Config.m_chMapMask > 0)
	{
		// 
		ToLogService("map", "ReadPlayer loading map mask. act_id={}, player_name={}", atorID, pPlayer->GetMainCha()->GetLogName());
		if (!_tab_mmask->ReadData(pPlayer))
		{
			ToLogService("map", "ReadPlayer failed: map mask read rejected. act_id={}, player_name={}", atorID, pPlayer->GetMainCha()->GetLogName());
			return false;
		}
		if (lMMaskDBID == 0)
		{
			if (!SavePlayerMMaskDBID(pPlayer))
			{
				ToLogService("map", "ReadPlayer failed: initial map mask DBID save rejected. act_id={}, player_name={}", atorID, pPlayer->GetMainCha()->GetLogName());
				return false;
			}
			ToLogService("map", "ReadPlayer initialized missing map mask DBID. act_id={}, player_name={}", atorID, pPlayer->GetMainCha()->GetLogName());
		}
	}

	if (!_tab_act->ReadAllData(pPlayer, pPlayer->GetDBActId()))
	{
		ToLogService("map", "ReadPlayer failed: act table read rejected. act_id={}, player_name={}", atorID, pPlayer->GetMainCha()->GetLogName());
		return false;
	}

	// 
	if (pPlayer->m_lGuildID > 0)
	{
		ToLogService("map", "ReadPlayer loading guild info. act_id={}, player_name={}, guild_id={}", atorID, pPlayer->GetMainCha()->GetLogName(), pPlayer->m_lGuildID);
		_tab_gld->GetGuildInfo(pPlayer->GetMainCha(), pPlayer->m_lGuildID);
		//long	lType = _tab_gld->GetTypeByID(pPlayer->GetMainCha()->getAttr(ATTR_GUILD));
		//if (lType >= 0)
		//	pPlayer->GetMainCha()->setAttr(ATTR_GUILD_TYPE, lType, 1);
	}
	//LG("enter_map", ".\n");
	ToLogService("map", "ReadPlayer core load succeeded. act_id={}, player_name={}", atorID, pPlayer->GetMainCha()->GetLogName());

	// 
	CKitbag		*pCKb;
	CCharacter	*pCMainC = pPlayer->GetMainCha();
	short	sItemNum = pCMainC->m_CKitbag.GetUseGridNum();
	g_kitbag[0] = '\0';
	if (_snprintf_s(g_kitbag, sizeof(g_kitbag), _TRUNCATE, RES_STRING(GM_GAMEDB_CPP_00021), pCMainC->getAttr(ATTR_GD), sItemNum) < 0)
	{
		ToLogService("trade", "kitbag header format overflow");
	}
	SItemGrid *pGridCont;
	CItemRecord *pCItem;
	pCKb = &(pCMainC->m_CKitbag);
	for (short i = 0; i < sItemNum; i++)
	{
		pGridCont = pCKb->GetGridContByNum(i);
		if (!pGridCont)
			continue;
		pCItem = GetItemRecordInfo(pGridCont->sID);
		if (!pCItem)
			continue;
		const size_t kitbagUsedLen = strnlen_s(g_kitbag, sizeof(g_kitbag));
		if (kitbagUsedLen >= sizeof(g_kitbag) ||
			_snprintf_s(g_kitbag + kitbagUsedLen, sizeof(g_kitbag) - kitbagUsedLen, _TRUNCATE, "%s[%d],%d;", pCItem->szName.c_str(), pGridCont->sID, pGridCont->sNum) < 0)
		{
			if (kitbagUsedLen < sizeof(g_kitbag)) g_kitbag[kitbagUsedLen] = '\0';
			ToLogService("trade", "kitbag item format overflow at grid {}", i);
			break;
		}
	}
	ToLogService("trade", "[CHA_ENTER] {} : {}", pCMainC->GetName(), g_kitbag);

    short	sItemTmpNum = pCMainC->m_pCKitbagTmp->GetUseGridNum();
	g_kitbagTmp[0] = '\0';
	if (_snprintf_s(g_kitbagTmp, sizeof(g_kitbagTmp), _TRUNCATE, RES_STRING(GM_GAMEDB_CPP_00022), sItemTmpNum) < 0)
	{
		ToLogService("trade", "kitbagTmp header format overflow");
	}
	pCKb = pCMainC->m_pCKitbagTmp;
	for (short i = 0; i < sItemTmpNum; i++)
	{
		pGridCont = pCKb->GetGridContByNum(i);
		if (!pGridCont)
			continue;
		pCItem = GetItemRecordInfo(pGridCont->sID);
		if (!pCItem)
			continue;
		const size_t kitbagTmpUsedLen = strnlen_s(g_kitbagTmp, sizeof(g_kitbagTmp));
		if (kitbagTmpUsedLen >= sizeof(g_kitbagTmp) ||
			_snprintf_s(g_kitbagTmp + kitbagTmpUsedLen, sizeof(g_kitbagTmp) - kitbagTmpUsedLen, _TRUNCATE, "%s[%d],%d;", pCItem->szName.c_str(), pGridCont->sID, pGridCont->sNum) < 0)
		{
			if (kitbagTmpUsedLen < sizeof(g_kitbagTmp)) g_kitbagTmp[kitbagTmpUsedLen] = '\0';
			ToLogService("trade", "kitbagTmp item format overflow at grid {}", i);
			break;
		}
	}
	ToLogService("trade", "[CHA_ENTER] {} : {}", pCMainC->GetName(), g_kitbagTmp);

	int	chStart = 0, chEnd = static_cast<int>(pPlayer->GetCurBankNum()) - 1;
	for (int i = chStart; i <= chEnd; i++)
	{
		if (_snprintf_s(g_kitbag, sizeof(g_kitbag), _TRUNCATE, RES_STRING(GM_GAMEDB_CPP_00023), i + 1) < 0)
		{
			ToLogService("trade", "bank kitbag header format overflow at slot {}", i + 1);
			break;
		}
		pCKb = pPlayer->GetBank(i);
		sItemNum = pCKb->GetUseGridNum();
		if (_snprintf_s(g_kitbag + strlen(g_kitbag), sizeof(g_kitbag) - strlen(g_kitbag), _TRUNCATE, "[%d]%d@;", i + 1, sItemNum) < 0)
		{
			ToLogService("trade", "bank kitbag slot count format overflow at slot {}", i + 1);
			break;
		}
		for (short i = 0; i < sItemNum; i++)
		{
			pGridCont = pCKb->GetGridContByNum(i);
			if (!pGridCont)
				continue;
			pCItem = GetItemRecordInfo(pGridCont->sID);
			if (!pCItem)
				continue;
			if (_snprintf_s(g_kitbag + strlen(g_kitbag), sizeof(g_kitbag) - strlen(g_kitbag), _TRUNCATE, "%s[%d],%d;", pCItem->szName.c_str(), pGridCont->sID, pGridCont->sNum) < 0)
			{
				ToLogService("trade", "bank kitbag item format overflow at slot {} grid {}", i + 1, i);
				break;
			}
		}
		ToLogService("trade", "[CHA_ENTER] {} : {}", pCMainC->GetName(), g_kitbag);
	}

	g_equip[0] = '\0';
	if (_snprintf_s(g_equip, sizeof(g_equip), _TRUNCATE, RES_STRING(GM_GAMEDB_CPP_00024), enumEQUIP_NUM) < 0)
	{
		ToLogService("trade", "equip header format overflow");
	}
	for (short i = 0; i < enumEQUIP_NUM; i++)
	{
		pGridCont = &pCMainC->m_SChaPart.SLink[i];
		if (!pGridCont)
			continue;
		pCItem = GetItemRecordInfo(pGridCont->sID);
		if (!pCItem)
			continue;
		const size_t equipUsedLen = strnlen_s(g_equip, sizeof(g_equip));
		if (equipUsedLen >= sizeof(g_equip) ||
			_snprintf_s(g_equip + equipUsedLen, sizeof(g_equip) - equipUsedLen, _TRUNCATE, "%s[%d],%d;", pCItem->szName.c_str(), pGridCont->sID, pGridCont->sNum) < 0)
		{
			if (equipUsedLen < sizeof(g_equip)) g_equip[equipUsedLen] = '\0';
			ToLogService("trade", "equip item format overflow at slot {}", i);
			break;
		}
	}
	ToLogService("trade", "[CHA_EQUIP] {} : {}", pCMainC->GetName(), g_equip);
	
	//
	ToLogService("map", "ReadPlayer finished. act_id={}, player_name={}", atorID, pPlayer->GetMainCha()->GetLogName());
	return true;
}

bool CGameDB::SavePlayer(CPlayer *pPlayer, char chSaveType)
{
	CDbScratchScope dbScratchScope;
	ToLogService("map", LogLevel::Debug, "CGameDB::SavePlayer requested. player_id={}, has_player={}, has_main_character={}, save_type={}",
		pPlayer ? pPlayer->GetDBChaId() : 0, pPlayer ? 1 : 0, (pPlayer && pPlayer->GetMainCha()) ? 1 : 0, static_cast<int>(chSaveType));
	if (!pPlayer || !pPlayer->GetMainCha())
	{
		ToLogService("map", "SavePlayer failed: invalid player context. save_type={}", static_cast<int>(chSaveType));
		return FALSE;
	}
	ToLogService("map", LogLevel::Debug, "SavePlayer started. player_id={}, player_name={}, save_type={}", pPlayer->GetDBChaId(), pPlayer->GetMainCha()->GetLogName(), static_cast<int>(chSaveType));

	if (pPlayer->GetMainCha()->GetPlayer() != pPlayer)
	{
		//LG("", "Player %p[dbid %u] %sPlayer %p\n",
		ToLogService("errors", LogLevel::Error, "save Player address {}[dbid {}], the character main player {}, the character's Player address {}",
			static_cast<void*>(pPlayer), pPlayer->GetDBChaId(), pPlayer->GetMainCha()->GetLogName(), static_cast<void*>(pPlayer->GetMainCha()->GetPlayer()));
		//pPlayer->SystemNotice("");
		pPlayer->SystemNotice(RES_STRING(GM_GAMEDB_CPP_00025));
		ToLogService("map", "SavePlayer failed: main character back-reference mismatch. player_id={}, player_name={}, save_type={}",
			pPlayer->GetDBChaId(), pPlayer->GetMainCha()->GetLogName(), static_cast<int>(chSaveType));
		return FALSE;
	}

	bool	bSaveMainCha = false, bSaveBoat = false, bSaveKitBag = false, bSaveMMask = false, bSaveBank = false;
    bool    bSaveKitBagTmp = false;
    bool    bSaveKBState = false;
	bool bResetMapMaskChange = false;
	if (!BeginTran())
	{
		ToLogService("map", "SavePlayer failed: BeginTran rejected. player_id={}, player_name={}, save_type={}",
			pPlayer->GetDBChaId(), pPlayer->GetMainCha()->GetLogName(), static_cast<int>(chSaveType));
		return false;
	}
	ToLogService("map", LogLevel::Debug, "SavePlayer transaction started. player_id={}, player_name={}, save_type={}", pPlayer->GetDBChaId(), pPlayer->GetMainCha()->GetLogName(), static_cast<int>(chSaveType));
	try
	{
		ULONGLONG	dwStartTick = GetSteadyTickMs();

		bSaveMainCha = _tab_cha->SaveAllData(pPlayer, chSaveType); // 
		ULONGLONG	dwSaveMainTick = GetSteadyTickMs();
		ToLogService("map", LogLevel::Debug, "SavePlayer SaveAllData result. player_id={}, player_name={}, save_type={}, result={}",
			pPlayer->GetDBChaId(), pPlayer->GetMainCha()->GetLogName(), static_cast<int>(chSaveType), bSaveMainCha);
		bSaveKitBag = _tab_res->SaveKitbagData(pPlayer->GetMainCha());
        //
        bSaveKitBagTmp = _tab_res->SaveKitbagTmpData(pPlayer->GetMainCha());
        //
        //bSaveKBState = _tab_cha->SaveKBState(pPlayer);
		ULONGLONG	dwSaveKbTick = GetSteadyTickMs();
		ToLogService("map", LogLevel::Debug, "SavePlayer kitbag save results. player_id={}, player_name={}, save_type={}, main_kitbag={}, temp_kitbag={}",
			pPlayer->GetDBChaId(), pPlayer->GetMainCha()->GetLogName(), static_cast<int>(chSaveType), bSaveKitBag, bSaveKitBagTmp);
		bSaveBank = _tab_res->SaveBankData(pPlayer, -1, false);
		ULONGLONG	dwSaveBankTick = GetSteadyTickMs();
		ToLogService("map", LogLevel::Debug, "SavePlayer bank save result. player_id={}, player_name={}, save_type={}, result={}",
			pPlayer->GetDBChaId(), pPlayer->GetMainCha()->GetLogName(), static_cast<int>(chSaveType), bSaveBank);
		if ((chSaveType != enumSAVE_TYPE_TIMER) && (g_Config.m_chMapMask > 0))
		{
			if (pPlayer->IsMapMaskChange())
			{
				ToLogService("map", "SavePlayer saving changed map mask. player_id={}, player_name={}, save_type={}",
					pPlayer->GetDBChaId(), pPlayer->GetMainCha()->GetLogName(), static_cast<int>(chSaveType));
				bSaveMMask = _tab_mmask->SaveData(pPlayer, TRUE);
				bResetMapMaskChange = bSaveMMask;
				ToLogService("map", LogLevel::Debug, "SavePlayer map mask save result. player_id={}, player_name={}, save_type={}, result={}",
					pPlayer->GetDBChaId(), pPlayer->GetMainCha()->GetLogName(), static_cast<int>(chSaveType), bSaveMMask);
			}
			else
			{
				bSaveMMask = true;
				ToLogService("map", "SavePlayer skipped map mask save: no changes. player_id={}, player_name={}, save_type={}",
					pPlayer->GetDBChaId(), pPlayer->GetMainCha()->GetLogName(), static_cast<int>(chSaveType));
			}
		}
		else
		{
			bSaveMMask = true;
			ToLogService("map", "SavePlayer skipped map mask save: mode/config bypass. player_id={}, player_name={}, save_type={}",
				pPlayer->GetDBChaId(), pPlayer->GetMainCha()->GetLogName(), static_cast<int>(chSaveType));
		}
		ULONGLONG	dwSaveMMaskTick = GetSteadyTickMs();
		bSaveBoat = _tab_boat->SaveAllData(pPlayer, chSaveType); // 
		ULONGLONG	dwSaveBoatTick = GetSteadyTickMs();
		ToLogService("map", LogLevel::Debug, "SavePlayer boat save result. player_id={}, player_name={}, save_type={}, result={}",
			pPlayer->GetDBChaId(), pPlayer->GetMainCha()->GetLogName(), static_cast<int>(chSaveType), bSaveBoat);

		//LG("", "%-8d%-8d%-8d%-8d%-8d%-8d.[%d %s]\n",
		ToLogService("common", "totalize {:8}main character {:8}main character kitbag {:8}bank {:8}big map {:8}boat {:8}.[{} {}]",
			dwSaveBoatTick - dwStartTick, dwSaveMainTick - dwStartTick, dwSaveKbTick - dwSaveMainTick, dwSaveBankTick - dwSaveKbTick, dwSaveMMaskTick - dwSaveBankTick, dwSaveBoatTick - dwSaveMMaskTick,
			pPlayer->GetDBChaId(), pPlayer->GetMainCha()->GetLogName());
	}
	catch (...)
	{
		//LG("enter_map", ".\n");
		ToLogService("map", "SavePlayer caught exception. player_id={}, player_name={}, save_type={}",
			pPlayer->GetDBChaId(), pPlayer->GetMainCha()->GetLogName(), static_cast<int>(chSaveType));
	}

	if (!bSaveMainCha || !bSaveBoat || !bSaveKitBag || !bSaveKitBagTmp || !bSaveBank || !bSaveMMask
		)
	{
		RollBack();
		ToLogService("map", "SavePlayer rolled back. player_id={}, player_name={}, save_type={}, main_cha={}, boat={}, kitbag={}, temp_kitbag={}, bank={}, mapmask={}",
			pPlayer->GetDBChaId(), pPlayer->GetMainCha()->GetLogName(), static_cast<int>(chSaveType),
			bSaveMainCha, bSaveBoat, bSaveKitBag, bSaveKitBagTmp, bSaveBank, bSaveMMask);
		return false;
	}
	if (!CommitTran())
	{
		ToLogService("map", "SavePlayer failed: CommitTran rejected. player_id={}, player_name={}, save_type={}",
			pPlayer->GetDBChaId(), pPlayer->GetMainCha()->GetLogName(), static_cast<int>(chSaveType));
		RollBack();
		return false;
	}
	if (bResetMapMaskChange)
	{
		pPlayer->ResetMapMaskChange();
	}
	if (bSaveBank)
	{
		pPlayer->SetBankSaveFlag(-1, false);
	}
	ToLogService("map", LogLevel::Debug, "SavePlayer committed transaction. player_id={}, player_name={}, save_type={}", pPlayer->GetDBChaId(), pPlayer->GetMainCha()->GetLogName(), static_cast<int>(chSaveType));

	//LG("enter_map", ".\n");
	ToLogService("map", LogLevel::Debug, "SavePlayer core save succeeded. player_id={}, player_name={}, save_type={}", pPlayer->GetDBChaId(), pPlayer->GetMainCha()->GetLogName(), static_cast<int>(chSaveType));
	//
	if (chSaveType != enumSAVE_TYPE_TIMER)
	{
		ToLogService("map", "SavePlayer building trade snapshots. player_id={}, player_name={}, save_type={}", pPlayer->GetDBChaId(), pPlayer->GetMainCha()->GetLogName(), static_cast<int>(chSaveType));
		CKitbag		*pCKb;
		CCharacter	*pCMainC = pPlayer->GetMainCha();
		short	sItemNum = pCMainC->m_CKitbag.GetUseGridNum();
		g_kitbag[0] = '\0';
		if (_snprintf_s(g_kitbag, sizeof(g_kitbag), _TRUNCATE, RES_STRING(GM_GAMEDB_CPP_00026), pCMainC->getAttr(ATTR_GD), sItemNum) < 0)
		{
			ToLogService("trade", "kitbag header format overflow (save)");
		}
		else
		{
			ToLogService("trade", "kitbag header prepared (save). player_name={}, gold={}, item_count={}", pCMainC->GetName(), pCMainC->getAttr(ATTR_GD), sItemNum);
		}
		SItemGrid *pGridCont;
		CItemRecord *pCItem;
		pCKb = &(pCMainC->m_CKitbag);
		for (short i = 0; i < sItemNum; i++)
		{
			pGridCont = pCKb->GetGridContByNum(i);
			if (!pGridCont)
				continue;
			pCItem = GetItemRecordInfo(pGridCont->sID);
			if (!pCItem)
				continue;
			const size_t saveKitbagUsedLen = strnlen_s(g_kitbag, sizeof(g_kitbag));
			if (saveKitbagUsedLen >= sizeof(g_kitbag) ||
				_snprintf_s(g_kitbag + saveKitbagUsedLen, sizeof(g_kitbag) - saveKitbagUsedLen, _TRUNCATE, "%s[%d],%d;", pCItem->szName.c_str(), pGridCont->sID, pGridCont->sNum) < 0)
			{
				if (saveKitbagUsedLen < sizeof(g_kitbag)) g_kitbag[saveKitbagUsedLen] = '\0';
				ToLogService("trade", "kitbag item format overflow at grid {} (save)", i);
				break;
			}
		}
		ToLogService("trade", "kitbag snapshot prepared (save). player_name={}, item_count={}", pCMainC->GetName(), sItemNum);
		ToLogService("trade", "[CHA_OUT] {} : {}", pCMainC->GetName(), g_kitbag);

        short	sItemTmpNum = pCMainC->m_pCKitbagTmp->GetUseGridNum();
		g_kitbagTmp[0] = '\0';
		if (_snprintf_s(g_kitbagTmp, sizeof(g_kitbagTmp), _TRUNCATE, RES_STRING(GM_GAMEDB_CPP_00022), sItemTmpNum) < 0)
		{
			ToLogService("trade", "kitbagTmp header format overflow (save)");
		}
		else
		{
			ToLogService("trade", "kitbagTmp header prepared (save). player_name={}, item_count={}", pCMainC->GetName(), sItemTmpNum);
		}
		pCKb = pCMainC->m_pCKitbagTmp;
		for (short i = 0; i < sItemTmpNum; i++)
		{
			pGridCont = pCKb->GetGridContByNum(i);
			if (!pGridCont)
				continue;
			pCItem = GetItemRecordInfo(pGridCont->sID);
			if (!pCItem)
				continue;
			const size_t saveKitbagTmpUsedLen = strnlen_s(g_kitbagTmp, sizeof(g_kitbagTmp));
			if (saveKitbagTmpUsedLen >= sizeof(g_kitbagTmp) ||
				_snprintf_s(g_kitbagTmp + saveKitbagTmpUsedLen, sizeof(g_kitbagTmp) - saveKitbagTmpUsedLen, _TRUNCATE, "%s[%d],%d;", pCItem->szName.c_str(), pGridCont->sID, pGridCont->sNum) < 0)
			{
				if (saveKitbagTmpUsedLen < sizeof(g_kitbagTmp)) g_kitbagTmp[saveKitbagTmpUsedLen] = '\0';
				ToLogService("trade", "kitbagTmp item format overflow at grid {} (save)", i);
				break;
			}
		}
		ToLogService("trade", "kitbagTmp snapshot prepared (save). player_name={}, item_count={}", pCMainC->GetName(), sItemTmpNum);
		ToLogService("trade", "[CHA_OUT] {} : {}", pCMainC->GetName(), g_kitbagTmp);

		g_equip[0] = '\0';
		if (_snprintf_s(g_equip, sizeof(g_equip), _TRUNCATE, RES_STRING(GM_GAMEDB_CPP_00024), enumEQUIP_NUM) < 0)
		{
			ToLogService("trade", "equip header format overflow (save)");
		}
		else
		{
			ToLogService("trade", "equip header prepared (save). player_name={}, slot_count={}", pCMainC->GetName(), static_cast<int>(enumEQUIP_NUM));
		}
		for (short i = 0; i < enumEQUIP_NUM; i++)
		{
			pGridCont = &pCMainC->m_SChaPart.SLink[i];
			if (!pGridCont)
				continue;
			pCItem = GetItemRecordInfo(pGridCont->sID);
			if (!pCItem)
				continue;
			const size_t saveEquipUsedLen = strnlen_s(g_equip, sizeof(g_equip));
			if (saveEquipUsedLen >= sizeof(g_equip) ||
				_snprintf_s(g_equip + saveEquipUsedLen, sizeof(g_equip) - saveEquipUsedLen, _TRUNCATE, "%s[%d],%d;", pCItem->szName.c_str(), pGridCont->sID, pGridCont->sNum) < 0)
			{
				if (saveEquipUsedLen < sizeof(g_equip)) g_equip[saveEquipUsedLen] = '\0';
				ToLogService("trade", "equip item format overflow at slot {} (save)", i);
				break;
			}
		}
		ToLogService("trade", "equip snapshot prepared (save). player_name={}, slot_count={}", pCMainC->GetName(), static_cast<int>(enumEQUIP_NUM));
		ToLogService("trade", "[CHA_EQUIP] {} : {}", pCMainC->GetName(), g_equip);

		int	chStart = 0, chEnd = static_cast<int>(pPlayer->GetCurBankNum()) - 1;
		if (_snprintf_s(g_kitbag, sizeof(g_kitbag), _TRUNCATE, RES_STRING(GM_GAMEDB_CPP_00023), pPlayer->GetCurBankNum()) < 0)
		{
			g_kitbag[0] = '\0';
			ToLogService("trade", "bank kitbag header format overflow (save)");
		}
		else
		{
			ToLogService("trade", "bank snapshot header prepared (save). player_name={}, bank_count={}", pCMainC->GetName(), pPlayer->GetCurBankNum());
			for (int i = chStart; i <= chEnd; i++)
			{
				pCKb = pPlayer->GetBank(i);
				sItemNum = pCKb->GetUseGridNum();
				ToLogService("trade", "bank snapshot slot prepared (save). player_name={}, bank_slot={}, item_count={}", pCMainC->GetName(), i + 1, sItemNum);
				const size_t saveBankUsedLen = strnlen_s(g_kitbag, sizeof(g_kitbag));
				if (saveBankUsedLen >= sizeof(g_kitbag) ||
					_snprintf_s(g_kitbag + saveBankUsedLen, sizeof(g_kitbag) - saveBankUsedLen, _TRUNCATE, "[%d]%d@;", i + 1, sItemNum) < 0)
				{
					if (saveBankUsedLen < sizeof(g_kitbag)) g_kitbag[saveBankUsedLen] = '\0';
					ToLogService("trade", "bank kitbag slot count format overflow at slot {} (save)", i + 1);
					break;
				}
				for (short i = 0; i < sItemNum; i++)
				{
					pGridCont = pCKb->GetGridContByNum(i);
					if (!pGridCont)
						continue;
					pCItem = GetItemRecordInfo(pGridCont->sID);
					if (!pCItem)
						continue;
					const size_t saveBankItemUsedLen = strnlen_s(g_kitbag, sizeof(g_kitbag));
					if (saveBankItemUsedLen >= sizeof(g_kitbag) ||
						_snprintf_s(g_kitbag + saveBankItemUsedLen, sizeof(g_kitbag) - saveBankItemUsedLen, _TRUNCATE, "%s[%d],%d;", pCItem->szName.c_str(), pGridCont->sID, pGridCont->sNum) < 0)
					{
						if (saveBankItemUsedLen < sizeof(g_kitbag)) g_kitbag[saveBankItemUsedLen] = '\0';
						ToLogService("trade", "bank kitbag item format overflow at slot {} grid {} (save)", i + 1, i);
						break;
					}
				}
			}
		}
		ToLogService("trade", "bank snapshot prepared (save). player_name={}, bank_count={}", pCMainC->GetName(), pPlayer->GetCurBankNum());
		ToLogService("trade", "[CHA_BANK] {} : {}", pCMainC->GetName(), g_kitbag);
	}
	else
	{
		ToLogService("map", "SavePlayer skipped trade snapshots for timer save. player_id={}, player_name={}, save_type={}", pPlayer->GetDBChaId(), pPlayer->GetMainCha()->GetLogName(), static_cast<int>(chSaveType));
	}
	//

	ToLogService("map", "SavePlayer finished. player_id={}, player_name={}, save_type={}", pPlayer->GetDBChaId(), pPlayer->GetMainCha()->GetLogName(), static_cast<int>(chSaveType));
	return true;
}

/*
// 
#include "lua_gamectrl.h"
extern char g_TradeName[][8]; 
#include "SystemDialog.h"

void CGameDB::Log(const char *type, const char *c1, const char *c2, const char *c3, const char *c4, const char *p, BOOL bAddToList)
{
	ToLogService("db", "CGameDB::Log requested. type={}, add_to_list={}", type ? type : "<null>", bAddToList ? 1 : 0);
	if(g_Config.m_bLogDB==FALSE) return;

	if(!_tab_log) return;

	char szSQL[8192];

	std::string escType = EscapeSqlLiteral(type);
	std::string escC1 = EscapeSqlLiteral(c1);
	std::string escC2 = EscapeSqlLiteral(c2);
	std::string escC3 = EscapeSqlLiteral(c3);
	std::string escC4 = EscapeSqlLiteral(c4);
	std::string escP = EscapeSqlLiteral(p);

	if (_snprintf_s(szSQL, sizeof(szSQL), _TRUNCATE,
		"insert gamelog (action, c1, c2, c3, c4, content) "
		"values('%s', '%s', '%s', '%s', '%s', '%s')",
		escType.c_str(), escC1.c_str(), escC2.c_str(), escC3.c_str(), escC4.c_str(), escP.c_str()) < 0)
	{
		ToLogService("errors", "gamelog SQL format overflow");
		return;
	}
	
	//if(bAddToList)
	{
		// SendMessage, , 
	//	extern HWND g_SysDlg;
	//	PostMessage(g_SysDlg, WM_USER_LOG, 0, 0);
	}
	//else
	{
		ExecLogSQL(szSQL);
	}
}

void CGameDB::Log1(int nType, const char *cha1, const char *cha2, const char *pszContent)
{
	ToLogService("db", "CGameDB::Log1 requested. log_type={}, has_cha1={}, has_cha2={}, has_content={}",
		nType, cha1 ? 1 : 0, cha2 ? 1 : 0, pszContent ? 1 : 0);
	Log( g_TradeName[nType], cha1, "", cha2, "", pszContent);
}


void CGameDB::Log2(int nType, CCharacter *pCha1, CCharacter *pCha2, const char *pszContent)
{
	ToLogService("db", "CGameDB::Log2 requested. log_type={}, has_cha1={}, has_cha2={}, has_content={}",
		nType, pCha1 ? 1 : 0, pCha2 ? 1 : 0, pszContent ? 1 : 0);
	if(!_tab_log) return;

	char szName1[32]    = "";
	char szName2[32]    = "";
	char szActName1[32] = "";
	char szActName2[32] = "";

	if(pCha1)
	{
		strncpy_s(szName1, sizeof(szName1), pCha1->GetName(), _TRUNCATE);
		if(pCha1->GetPlayer()) strncpy_s(szActName1, sizeof(szActName1), pCha1->GetPlayer()->GetActName(), _TRUNCATE);
	}
	if(pCha2)
	{
		strncpy_s(szName2, sizeof(szName2), pCha2->GetName(), _TRUNCATE);
		if(pCha2->GetPlayer()) strncpy_s(szActName2, sizeof(szActName2), pCha2->GetPlayer()->GetActName(), _TRUNCATE);
	}
	
	Log(g_TradeName[nType], szName1, szActName1, szName2, szActName2, pszContent);
}*/

//===============CTableGuild Begin===========================================
bool CTableGuild::Init(void)
{
	CDbScratchScope dbScratchScope;
	ToLogService("common", "CTableGuild::Init requested. table={}", _get_table());
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE, "select \
				guild_id, guild_name, motto, passwd, leader_id, exp, member_total,\
				try_total, disband_date \
				from %s \
				where 1=2", \
				_get_table()) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("map", "Guild init SQL build overflow. table={}", _get_table());
		return false;
	}
	if (strlen(g_sql) >= SQL_MAXLEN)
	{
		//FILE	*pf = fopen("log\\SQL.txt", "a+");
		FILE	*pf = fopen("log\\SQLsentence_length_slopover.txt", "a+");
		if (pf)
		{
			fprintf(pf, "%s\n\n", g_sql);
			fclose(pf);
		}
		//LG("enter_map", "SQL!\n");
		ToLogService("map", "Guild init exceeded SQL_MAXLEN. table={}, sql_length={}", _get_table(), strlen(g_sql));
		return false;
	}
	short sExec =  exec_sql_direct(g_sql);
	if (!DBOK(sExec))
	{
		//MessageBox(0, "(guild)", "", MB_OK);
		char buffer[255];
		if (_snprintf_s(buffer, sizeof(buffer), _TRUNCATE, RES_STRING(GM_GAMEDB_CPP_00001), "guild") < 0)
		{
			ToLogService("errors", "error message format overflow: guild");
		}
		ToLogService("map", "Guild init execute failed. table={}, exec_result={}", _get_table(), sExec);
		MessageBox(0, buffer, RES_STRING(GM_GAMEDB_CPP_00002), MB_OK);
		return false;
	}

	ToLogService("map", "Guild init succeeded. table={}", _get_table());
	return true;
}

long CTableGuild::Create(CCharacter* pCha, char *guildname, cChar *passwd)
{
	ToLogService("common", "CTableGuild::Create requested. has_character={}, guild_name={}",
		pCha ? 1 : 0, guildname ? guildname : "<null>");
	long l_ret_guild_id	=0;
	string buf[1]; 
	char sql[SQL_MAXLEN];
	if (!pCha || !guildname || !passwd)
	{
		ToLogService("map", "Guild create failed: invalid input. has_character={}, has_guild_name={}, has_password={}",
			pCha ? 1 : 0, guildname ? 1 : 0, passwd ? 1 : 0);
		return 0;
	}
	const std::string hashedPasswd = HashGuildPassword(passwd);
	if (hashedPasswd.empty())
	{
		pCha->SystemNotice(RES_STRING(GM_GAMEDB_CPP_00031));
		ToLogService("map", "Guild create failed: password hashing rejected. leader_id={}, guild_name={}", pCha->GetID(), guildname);
		return 0;
	}

	while(true)
	{
		//ID
		const char *param = "isnull(min(guild_id),0)";
		char filter[80];
		if (strcpy_s(filter, sizeof(filter), "guild_id >0 and leader_id =0") != 0)
		{
			ToLogService("map", "Guild create failed: filter copy rejected. leader_id={}, guild_name={}", pCha->GetID(), guildname);
			return 0;
		}
		bool ret = _get_row(buf, 1, param, filter);
		if (!ret)	
		{
			pCha->SystemNotice(RES_STRING(GM_GAMEDB_CPP_00027));
			ToLogService("common", "found consortia system occur SQL operator error.");
			ToLogService("map", "Guild create failed: free guild id lookup rejected. leader_id={}, guild_name={}", pCha->GetID(), guildname);
			return 0;
		}
		try { l_ret_guild_id = std::stol(buf[0]); }
		catch (...)
		{
			l_ret_guild_id = 0;
			ToLogService("map", "Guild create failed: guild id conversion rejected. leader_id={}, guild_name={}, raw_value={}", pCha->GetID(), guildname, buf[0]);
		}
		if(!l_ret_guild_id)		
		{
			pCha->SystemNotice(RES_STRING(GM_GAMEDB_CPP_00030));
			ToLogService("map", "Guild create failed: no free guild id. leader_id={}, guild_name={}", pCha->GetID(), guildname);
			return 0;
		}

		

			if (_snprintf_s(sql, sizeof(sql), _TRUNCATE,
				"update %s set leader_id = ?, passwd = ?, guild_name = ?, exp =0, member_total =1,try_total =0 where leader_id =0 and guild_id = ?",
				_get_table()) < 0)
			{
				pCha->SystemNotice(RES_STRING(GM_GAMEDB_CPP_00031));
				ToLogService("map", "Guild create failed: guild update SQL build overflow. leader_id={}, guild_id={}, guild_name={}", pCha->GetID(), l_ret_guild_id, guildname);
				return 0;
			}

			if (!begin_tran())
			{
				pCha->SystemNotice(RES_STRING(GM_GAMEDB_CPP_00031));
				ToLogService("map", "Guild create failed: begin_tran rejected. leader_id={}, guild_id={}, guild_name={}", pCha->GetID(), l_ret_guild_id, guildname);
				return 0;
			}

			std::lock_guard<std::recursive_mutex> dbLock(_db->connection_mutex());
			ScopedSqlStatement stmt(_hdbc);
			SQLHSTMT hstmt = stmt.get();
			SQLRETURN l_sqlret = stmt.AllocResult();
			if (!SQL_SUCCEEDED(l_sqlret))
			{
				handle_err(_hdbc, SQL_HANDLE_DBC, l_sqlret);
				pCha->SystemNotice(RES_STRING(GM_GAMEDB_CPP_00031));
				ToLogService("map", "Guild create failed: guild update statement allocation rejected. leader_id={}, guild_id={}, guild_name={}, exec_result={}", pCha->GetID(), l_ret_guild_id, guildname, l_sqlret);
				this->rollback();
				return 0;
			}

			bool updateOk = false;
			bool shouldRetry = false;
			SQLINTEGER leaderIDParam = static_cast<SQLINTEGER>(pCha->GetID());
			SQLINTEGER guildIDParam = static_cast<SQLINTEGER>(l_ret_guild_id);
			SQLLEN leaderIDInd = 0;
			SQLLEN guildIDInd = 0;
			SQLLEN passwdLen = static_cast<SQLLEN>(hashedPasswd.length());
			SQLLEN guildNameLen = static_cast<SQLLEN>(strlen(guildname ? guildname : ""));
			do
			{
				l_sqlret = stmt.SetQueryTimeout();
				if (!SQL_SUCCEEDED(l_sqlret))
				{
					handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, sql);
					break;
				}

				l_sqlret = SQLPrepare(hstmt, reinterpret_cast<SQLCHAR*>(sql), SQL_NTS);
				if (!SQL_SUCCEEDED(l_sqlret))
				{
					handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, sql);
					break;
				}

				l_sqlret = SQLBindParameter(hstmt, 1, SQL_PARAM_INPUT, SQL_C_SLONG, SQL_INTEGER,
					0, 0, &leaderIDParam, 0, &leaderIDInd);
				if (!SQL_SUCCEEDED(l_sqlret))
				{
					handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, sql);
					break;
				}

				l_sqlret = SQLBindParameter(hstmt, 2, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_VARCHAR,
					static_cast<SQLULEN>(passwdLen), 0, const_cast<char*>(hashedPasswd.c_str()), static_cast<SQLLEN>(passwdLen + 1), &passwdLen);
				if (!SQL_SUCCEEDED(l_sqlret))
				{
					handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, sql);
					break;
				}

				l_sqlret = SQLBindParameter(hstmt, 3, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_VARCHAR,
					static_cast<SQLULEN>(guildNameLen), 0, const_cast<char*>(guildname ? guildname : ""), static_cast<SQLLEN>(guildNameLen + 1), &guildNameLen);
				if (!SQL_SUCCEEDED(l_sqlret))
				{
					handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, sql);
					break;
				}

				l_sqlret = SQLBindParameter(hstmt, 4, SQL_PARAM_INPUT, SQL_C_SLONG, SQL_INTEGER,
					0, 0, &guildIDParam, 0, &guildIDInd);
				if (!SQL_SUCCEEDED(l_sqlret))
				{
					handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, sql);
					break;
				}

				l_sqlret = SQLExecute(hstmt);
				if (!SQL_SUCCEEDED(l_sqlret))
				{
					handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, sql);
					break;
				}

				SQLLEN affectedRows = 0;
				l_sqlret = SQLRowCount(hstmt, &affectedRows);
				if (!SQL_SUCCEEDED(l_sqlret))
				{
					handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, sql);
					break;
				}

				if (affectedRows != 1)
				{
					shouldRetry = true;
					ToLogService("map", "Guild create retrying: guild update affected unexpected row-count. leader_id={}, guild_id={}, guild_name={}, affected_rows={}",
						pCha->GetID(), l_ret_guild_id, guildname, static_cast<long long>(affectedRows));
					break;
				}

				updateOk = true;
			} while (0);

			if (shouldRetry)
			{
				this->rollback();
				continue;
			}
			if (!updateOk)
			{
				pCha->SystemNotice(RES_STRING(GM_GAMEDB_CPP_00031));
				ToLogService("map", "Guild create failed: guild update execute rejected. leader_id={}, guild_id={}, guild_name={}, exec_result={}", pCha->GetID(), l_ret_guild_id, guildname, l_sqlret);
				this->rollback();
				return 0;
			}
			ToLogService("map", "Guild create reserved guild slot. leader_id={}, guild_id={}, guild_name={}", pCha->GetID(), l_ret_guild_id, guildname);
		

		break;
	}
	if (_snprintf_s(sql, sizeof(sql), _TRUNCATE,
		"update character set guild_id =%d,guild_stat =0,guild_permission =%d \
								where atorID =%d", l_ret_guild_id, emGldPermMax, pCha->GetID()) < 0)
	{
		ToLogService("map", "Guild create failed: character link SQL build overflow. leader_id={}, guild_id={}, guild_name={}", pCha->GetID(), l_ret_guild_id, guildname);
		this->rollback();
		return 0;
	}
	SQLRETURN l_sqlret_char = exec_sql_direct(sql);
	if (!DBOK(l_sqlret_char))
	{
		pCha->SystemNotice(RES_STRING(GM_GAMEDB_CPP_00031));
		ToLogService("common", "guild create: failed to update character guild_id=%d, char_id=%d", l_ret_guild_id, pCha->GetID());
		ToLogService("map", "Guild create failed: character link execute rejected. leader_id={}, guild_id={}, guild_name={}, exec_result={}", pCha->GetID(), l_ret_guild_id, guildname, l_sqlret_char);
		this->rollback();
		return 0;
	}
	if (get_affected_rows() != 1)
	{
		pCha->SystemNotice(RES_STRING(GM_GAMEDB_CPP_00031));
		ToLogService("common", "guild create: character guild link affected unexpected rows, guild_id=%d, char_id=%d", l_ret_guild_id, pCha->GetID());
		ToLogService("map", "Guild create failed: character link affected unexpected row-count. leader_id={}, guild_id={}, guild_name={}, affected_rows={}", pCha->GetID(), l_ret_guild_id, guildname, get_affected_rows());
		this->rollback();
		return 0;
	}
	if (!commit_tran())
	{
		pCha->SystemNotice(RES_STRING(GM_GAMEDB_CPP_00031));
		ToLogService("map", "Guild create failed: commit_tran rejected. leader_id={}, guild_id={}, guild_name={}", pCha->GetID(), l_ret_guild_id, guildname);
		this->rollback();
		return 0;
	}
	ToLogService("map", "Guild create updated character link. leader_id={}, guild_id={}, guild_name={}", pCha->GetID(), l_ret_guild_id, guildname);

	// Guild created and character link updated successfully: broadcast to GameServerGroup
	auto l_wpk = net::msg::serialize(net::msg::GmGuildCreateMessage{(int64_t)l_ret_guild_id, guildname, g_GetJobName(uShort(pCha->getAttr(ATTR_JOB))), (int64_t)uShort(pCha->getAttr(ATTR_LV))});
	pCha->ReflectINFof(pCha,l_wpk);
	ToLogService("map", "Guild create broadcasted creation. leader_id={}, guild_id={}, guild_name={}", pCha->GetID(), l_ret_guild_id, guildname);

	ToLogService("map", "Guild create succeeded. leader_id={}, guild_id={}, guild_name={}", pCha->GetID(), l_ret_guild_id, guildname);
    return l_ret_guild_id;	//,ID
}

bool CTableGuild::ListAll(CCharacter* pCha ,char disband_days)
{
	ToLogService("common", "CTableGuild::ListAll requested. has_character={}, guild_id={}, disband_days={}",
		pCha ? 1 : 0, pCha ? pCha->GetValidGuildID() : 0, static_cast<int>(disband_days));
	
	const char *sql_syntax =0;
	if(!pCha || disband_days<1)
	{
		ToLogService("map", "Guild list-all failed: invalid input. has_character={}, disband_days={}", pCha ? 1 : 0, static_cast<int>(disband_days));
		return false;
	}
	else{
		sql_syntax =
			"select gld.guild_id, gld.guild_name, gld.motto, gld.leader_id, cha.atorNome leader_name, gld.exp, gld.member_total "
			"from guild As gld, character As cha where gld.leader_id =cha.atorID";
	}
	bool ret = false;
	char sql[SQL_MAXLEN];
	if (strcpy_s(sql, sizeof(sql), sql_syntax) != 0)
	{
		ToLogService("map", "Guild list-all failed: SQL syntax copy rejected. character_name={}, disband_days={}", pCha->GetLogName(), static_cast<int>(disband_days));
		return false;
	}
	ToLogService("map", "Guild list-all started. character_name={}, disband_days={}", pCha->GetLogName(), static_cast<int>(disband_days));

	// 
	SQLRETURN sqlret = SQL_SUCCESS;
	std::lock_guard<std::recursive_mutex> dbLock(_db->connection_mutex());
	ScopedSqlStatement stmt(_hdbc);
	SQLHSTMT hstmt = stmt.get();

	try
	{
		sqlret = stmt.AllocResult();
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(_hdbc, SQL_HANDLE_DBC, sqlret);

			throw 1;
		}

		sqlret = stmt.SetQueryTimeout();
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			throw 2;
		}

		sqlret = SQLPrepare(hstmt, reinterpret_cast<SQLCHAR*>(sql), SQL_NTS);
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			throw 3;
		}

		sqlret = SQLExecute(hstmt);
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			throw 4;
		}

		SqlBigIntColumn guildIdCol;
		SqlTextColumn<MAX_DATALEN> guildNameCol;
		SqlTextColumn<MAX_DATALEN> mottoCol;
		SqlTextColumn<MAX_DATALEN> leaderNameCol;
		SqlBigIntColumn expCol;
		SqlIntColumn memberTotalCol;
		sqlret = SQLBindCol(hstmt, 1, SQL_C_SBIGINT, &guildIdCol.value, sizeof(guildIdCol.value), &guildIdCol.length);
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			throw 5;
		}
		sqlret = SQLBindCol(hstmt, 2, SQL_C_CHAR, guildNameCol.data(), guildNameCol.capacity(), &guildNameCol.length);
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			throw 6;
		}
		sqlret = SQLBindCol(hstmt, 3, SQL_C_CHAR, mottoCol.data(), mottoCol.capacity(), &mottoCol.length);
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			throw 7;
		}
		sqlret = SQLBindCol(hstmt, 5, SQL_C_CHAR, leaderNameCol.data(), leaderNameCol.capacity(), &leaderNameCol.length);
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			throw 8;
		}
		sqlret = SQLBindCol(hstmt, 6, SQL_C_SBIGINT, &expCol.value, sizeof(expCol.value), &expCol.length);
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			throw 9;
		}
		sqlret = SQLBindCol(hstmt, 7, SQL_C_SLONG, &memberTotalCol.value, sizeof(memberTotalCol.value), &memberTotalCol.length);
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			throw 10;
		}

		//  :     (20   )
		{
			net::msg::McListGuildMessage page;
			size_t totalEntries = 0;
			size_t pageCount = 0;
			for (;;)
			{
				sqlret = SQLFetch(hstmt);
				if (DBNODATA(sqlret))
				{
					break;
				}
				if (!DBOK(sqlret))
				{
					handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
					throw 11;
				}
				if (sqlret != SQL_SUCCESS)
				{
					handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
				}
				const int64_t guildId = guildIdCol.isNull() ? 0 : static_cast<int64_t>(guildIdCol.value);
				const int64_t memberTotal = memberTotalCol.isNull() ? 0 : static_cast<int64_t>(memberTotalCol.value);
				const int64_t exp = expCol.isNull() ? 0 : static_cast<int64_t>(expCol.value);
				page.entries.push_back({
					guildId,
					guildNameCol.str(),
					mottoCol.str(),
					leaderNameCol.str(),
					memberTotal,
					exp
				});
				++totalEntries;
				if (page.entries.size() == 20) {
					auto l_wpk = net::msg::serialize(page);
					pCha->ReflectINFof(pCha, l_wpk);
					++pageCount;
					ToLogService("map", "Guild list-all dispatched full page. character_name={}, page_index={}, entries_dispatched={}, total_entries={}",
						pCha->GetLogName(), pageCount, page.entries.size(), totalEntries);
					page.entries.clear();
				}
			}
			//    (  )
			auto l_wpk = net::msg::serialize(page);
			pCha->ReflectINFof(pCha, l_wpk);
			++pageCount;
			ToLogService("map", "Guild list-all dispatched final page. character_name={}, page_index={}, entries_dispatched={}, total_entries={}",
				pCha->GetLogName(), pageCount, page.entries.size(), totalEntries);
		}

		ret = true;
		ToLogService("map", "Guild list-all succeeded. character_name={}, disband_days={}", pCha->GetLogName(), static_cast<int>(disband_days));
	}catch(int&e)
	{
		//LG("", "ODBC %d\n",e);
		ToLogService("common", "found consortia process ODBC interfance transfer error,position ID:{}",e);
		ToLogService("map", "Guild list-all caught ODBC exception. character_name={}, disband_days={}, position_id={}", pCha->GetLogName(), static_cast<int>(disband_days), e);
	}catch (...)
	{
		//LG("", "Unknown Exception raised when list all guilds\n");
		ToLogService("common", "Unknown Exception raised when list all guilds");
		ToLogService("map", "Guild list-all caught unknown exception. character_name={}, disband_days={}", pCha->GetLogName(), static_cast<int>(disband_days));
	}

	return ret;
}
void CTableGuild::TryFor(CCharacter* pCha, uLong guildid)
{
	CDbScratchScope dbScratchScope;
	ToLogService("common", "CTableGuild::TryFor requested. has_character={}, guild_id={}",
		pCha ? 1 : 0, guildid);
	if (!pCha)
	{
		ToLogService("map", "Guild TryFor failed: character context is null. guild_id={}", guildid);
		return;
	}
	if( pCha->HasGuild() )
	{
		//pCha->SystemNotice( "%s,!", pCha->GetGuildName() );
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00032), pCha->GetGuildName() );
		ToLogService("map", "Guild TryFor rejected: character already has guild. character_name={}, guild_id={}, current_guild={}", pCha->GetName(), guildid, pCha->GetGuildName());
		return;
	}
	else if( guildid == pCha->GetGuildID() )
	{
		//pCha->SystemNotice( "%s!", pCha->GetGuildName() );
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00033), pCha->GetGuildName() );
		ToLogService("map", "Guild TryFor rejected: requested guild matches current guild id. character_name={}, guild_id={}", pCha->GetName(), guildid);
		return;
	}

	string buf[3];
	char filter[80];
	const char	*	param	="guild_id";
	if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "leader_id >0 and guild_id =%d", guildid) < 0)
	{
		ToLogService("map", "Guild TryFor failed: existence filter build overflow. character_name={}, guild_id={}", pCha->GetName(), guildid);
		return;
	}
	int l_ret =_get_row(buf,3,param,filter);
	if(!DBOK(l_ret))
	{
		//pCha->SystemNotice(".");
		pCha->SystemNotice(RES_STRING(GM_GAMEDB_CPP_00034));
		//LG("","[%s][ID=%d]SQL.\n",pCha->GetName(),guildid);
		ToLogService("common", "character[{}]apply join in consortia [ID={}] carry out SQL failed.",pCha->GetName(),guildid);
		ToLogService("map", "Guild TryFor failed: guild existence lookup rejected. character_name={}, guild_id={}, get_row_result={}", pCha->GetName(), guildid, l_ret);
		return;
	}else if(get_affected_rows() !=1)
	{
		//pCha->SystemNotice(".");
		pCha->SystemNotice(RES_STRING(GM_GAMEDB_CPP_00035));
		ToLogService("map", "Guild TryFor rejected: guild existence affected unexpected row-count. character_name={}, guild_id={}, affected_rows={}", pCha->GetName(), guildid, get_affected_rows());
		return;
	}
	param	="c.guild_id, c.guild_stat, g.guild_name";
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE,
		"select %s from character c,guild g where c.guild_id =g.guild_id and c.atorID =%d and g.guild_id <>%d",
		param, pCha->GetID(), guildid) < 0)
	{
		ToLogService("map", "Guild TryFor failed: character guild comparison filter build overflow. character_name={}, guild_id={}", pCha->GetName(), guildid);
		return;
	}
	std::vector<std::vector<std::string> > tryForRows;
	const bool tryForLookupOk = getalldata(g_sql, tryForRows);
	if(!tryForLookupOk || tryForRows.size() != 1 || tryForRows[0].size() < 3)
	{
		//pCha->SystemNotice(".");
		pCha->SystemNotice(RES_STRING(GM_GAMEDB_CPP_00034));
		//LG("","[%s][ID=%d]SQL.\n",pCha->GetName(),guildid);
		ToLogService("common", "character[{}]apply join in consortia [ID={}] carry out SQL failed.",pCha->GetName(),guildid);
		ToLogService("map", "Guild TryFor failed: character guild state lookup rejected. character_name={}, guild_id={}, query_result={}, row_count={}", pCha->GetName(), guildid, tryForLookupOk ? 1 : 0, static_cast<int>(tryForRows.size()));
		return;
	}
	for (int i = 0; i < 3; ++i)
	{
		buf[i] = tryForRows[0][i];
	}

	// 
	string bufnew[1];
	param	="guild_name";
	if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "guild_id =%d", guildid) < 0)
	{
		ToLogService("map", "Guild TryFor failed: guild name filter build overflow. character_name={}, guild_id={}", pCha->GetName(), guildid);
		return;
	}
	int	 l_retrow =0;
	l_ret = _get_row(bufnew, 1, param, filter, &l_retrow);
	if(l_retrow ==1)
	{
		ToLogService("map", "Guild TryFor loaded guild name. character_name={}, guild_id={}, guild_name={}", pCha->GetName(), guildid, bufnew[0]);
	}else
	{
		//LG( "", "TryFor%sID[0x%X]!", pCha->GetName(), guildid );
		ToLogService("common", "TryFor: character {} apply consortia ID[0x{:X}]is inexistence!", pCha->GetName(), guildid );
		ToLogService("map", "Guild TryFor failed: guild name lookup returned unexpected row-count. character_name={}, guild_id={}, affected_rows={}", pCha->GetName(), guildid, l_retrow);
		//pCha->SystemNotice( "!" );
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00036) );
		return;
	}

	// 
	strncpy_s( pCha->GetPlayer()->m_szTempGuildName, sizeof(pCha->GetPlayer()->m_szTempGuildName), bufnew[0].c_str(), _TRUNCATE );

	int currentGuildId = 0;
	if (!TryParseSqlIntLiteral(buf[0].c_str(), currentGuildId))
	{
		pCha->SystemNotice(RES_STRING(GM_GAMEDB_CPP_00034));
		ToLogService("map", "Guild TryFor failed: invalid current guild id literal. character_name={}, requested_guild_id={}, raw_current_guild_id={}",
			pCha->GetName(), guildid, buf[0]);
		return;
	}

	if (currentGuildId)
	{
		int status = 0;
		if (!TryParseSqlIntLiteral(buf[1].c_str(), status))
		{
			pCha->SystemNotice(RES_STRING(GM_GAMEDB_CPP_00034));
			ToLogService("map", "Guild TryFor failed: invalid current guild status literal. character_name={}, requested_guild_id={}, current_guild_id={}, raw_current_guild_status={}",
				pCha->GetName(), guildid, currentGuildId, buf[1]);
			return;
		}

		if (status == emGldMembStatNormal)
		{
			pCha->SystemNotice(RES_STRING(GM_GAMEDB_CPP_00037),buf[2].c_str());
			ToLogService("map", "Guild TryFor rejected: character already belongs to another guild. character_name={}, requested_guild_id={}, current_guild_name={}", pCha->GetName(), guildid, buf[2]);
			return;
		}
		else if(status == emGldMembStatTry && pCha->GetPlayer()->m_GuildState.IsFalse(emGuildReplaceOldTry))
		{
			pCha->GetPlayer()->m_GuildState.SetBit(emGuildReplaceOldTry);
			pCha->GetPlayer()->m_lTempGuildID = guildid;
			//  :     
			auto l_wpk = net::msg::serialize(net::msg::McGuildTryForCfmMessage{buf[2].c_str()});
			pCha->ReflectINFof(pCha,l_wpk);
			ToLogService("map", "Guild TryFor requested confirmation to replace old try guild. character_name={}, requested_guild_id={}, current_guild_name={}", pCha->GetName(), guildid, buf[2]);
			return;
		}
	}else
	{
		ToLogService("map", "Guild TryFor proceeding directly to confirmation. character_name={}, guild_id={}", pCha->GetName(), guildid);
		TryForConfirm(pCha,guildid);
	}
}
void CTableGuild::TryForConfirm(CCharacter* pCha, uLong guildid)
{
	ToLogService("common", "CTableGuild::TryForConfirm requested. has_character={}, guild_id={}",
		pCha ? 1 : 0, guildid);
	if (!pCha)
	{
		ToLogService("map", "Guild TryForConfirm failed: character context is null. guild_id={}", guildid);
		return;
	}
	char sql[SQL_MAXLEN];
	ToLogService("map", "Guild TryForConfirm started. character_name={}, guild_id={}", pCha->GetName(), guildid);

	if( pCha->HasGuild() )
	{
		//pCha->SystemNotice( "%s,!", pCha->GetGuildName() );
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00038), pCha->GetGuildName() );
		ToLogService("map", "Guild TryForConfirm rejected: character already has guild. character_name={}, guild_id={}, current_guild={}", pCha->GetName(), guildid, pCha->GetGuildName());
		return;
	}

	DWORD dwOldGuildID = pCha->GetGuildID();

		// 
	if( !begin_tran() )
	{
		//pCha->SystemNotice( "!" );
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00039) );
		ToLogService("map", "Guild TryForConfirm failed: begin_tran rejected. character_name={}, guild_id={}", pCha->GetName(), guildid);
		return;
	}

	if (_snprintf_s(sql, sizeof(sql), _TRUNCATE,
		"update character set guild_id =%d ,guild_stat =1,guild_permission =0\
						where atorID =%d and\
								%d in (select guild_id from guild where leader_id >0 and guild_id =%d and try_total <%d and member_total <%d)",
		guildid, pCha->GetID(), guildid, guildid, emMaxTryMemberNum, emMaxMemberNum) < 0)
	{
		this->rollback();
		pCha->SystemNotice(RES_STRING(GM_GAMEDB_CPP_00040));
		ToLogService("map", "Guild TryForConfirm failed: character update SQL build overflow. character_name={}, guild_id={}, character_id={}",
			pCha->GetName(), guildid, pCha->GetID());
		return;
	}
	SQLRETURN l_sqlret =exec_sql_direct(sql);
	if( !DBOK( l_sqlret ) || get_affected_rows() != 1 )
	{
		this->rollback();
		//pCha->SystemNotice( "!" );
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00040) );
		ToLogService("map", "Guild TryForConfirm failed: character update rejected. character_name={}, guild_id={}, exec_result={}, affected_rows={}",
			pCha->GetName(), guildid, static_cast<int>(l_sqlret), get_affected_rows());
		return;
	}

	if (_snprintf_s(sql, sizeof(sql), _TRUNCATE, "update guild set try_total =try_total +1 where guild_id =%d", guildid) < 0)
	{
		this->rollback();
		pCha->SystemNotice(RES_STRING(GM_GAMEDB_CPP_00040));
		ToLogService("map", "Guild TryForConfirm failed: try_total increment SQL build overflow. character_name={}, guild_id={}",
			pCha->GetName(), guildid);
		return;
	}
	l_sqlret =exec_sql_direct(sql);
	if( !DBOK( l_sqlret ) || get_affected_rows() != 1 )
	{
		this->rollback();
		//pCha->SystemNotice( "!" );
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00040) );
		ToLogService("map", "Guild TryForConfirm failed: try_total increment rejected. character_name={}, guild_id={}, exec_result={}, affected_rows={}",
			pCha->GetName(), guildid, static_cast<int>(l_sqlret), get_affected_rows());
		return;
	}

	// 
	if( dwOldGuildID && pCha->GetPlayer()->m_GuildState.IsTrue(emGuildReplaceOldTry) )
	{
		if (_snprintf_s(sql, sizeof(sql), _TRUNCATE, "update guild set try_total =try_total -1 where guild_id =%d and try_total > 0",
			dwOldGuildID) < 0)
		{
			this->rollback();
			pCha->SystemNotice(RES_STRING(GM_GAMEDB_CPP_00041));
			ToLogService("map", "Guild TryForConfirm failed: old guild decrement SQL build overflow. character_name={}, guild_id={}, old_guild_id={}",
				pCha->GetName(), guildid, dwOldGuildID);
			return;
		}
		SQLRETURN l_sqlret = exec_sql_direct(sql);
		if( !DBOK( l_sqlret ) || get_affected_rows() != 1 )
		{
			this->rollback();
			//pCha->SystemNotice( "!" );
			pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00041) );
			ToLogService("map", "Guild TryForConfirm failed: old guild decrement rejected. character_name={}, guild_id={}, old_guild_id={}, exec_result={}, affected_rows={}",
				pCha->GetName(), guildid, dwOldGuildID, static_cast<int>(l_sqlret), get_affected_rows());
			return;
		}
	}

	if( !commit_tran() )
	{
		this->rollback();
		//pCha->SystemNotice( "!" );
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00040) );
		ToLogService("map", "Guild TryForConfirm failed: commit_tran rejected. character_name={}, guild_id={}, old_guild_id={}",
			pCha->GetName(), guildid, dwOldGuildID);
		return;
	}

	// 
	pCha->SetGuildID( guildid );
	pCha->SetGuildState( emGldMembStatTry );

	pCha->SetGuildName( pCha->GetPlayer()->m_szTempGuildName );
	//pCha->SystemNotice( "!%s,.", pCha->GetGuildName() );
	pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00042), pCha->GetGuildName() );
	ToLogService("map", "Guild TryForConfirm succeeded. character_name={}, guild_id={}, guild_name={}, replaced_old_try={}",
		pCha->GetName(), guildid, pCha->GetGuildName(),
		pCha->GetPlayer()->m_GuildState.IsTrue(emGuildReplaceOldTry) ? 1 : 0);
}


bool CTableGuild::GetGuildBank(uLong guildid, CKitbag * bag){
	ToLogService("common", "CTableGuild::GetGuildBank requested. guild_id={}, has_bag={}", guildid, bag ? 1 : 0);
	if (!bag)
	{
		ToLogService("map", "GetGuildBank failed: null bag. guild_id={}", guildid);
		return false;
	}
	char sql[SQL_MAXLEN];
	if (_snprintf_s(sql, sizeof(sql), _TRUNCATE, "select bank from %s where guild_id = %d", _get_table(), guildid) < 0)
	{
		ToLogService("map", "GetGuildBank failed: SQL build overflow. guild_id={}", guildid);
		return false;
	}
	std::vector<std::vector<std::string> > rows;
	if (getalldata(sql, rows) && rows.size() == 1 && !rows[0].empty())
	{
		std::string bankPayload = rows[0][0];
		if (bankPayload.length() == 0){
			bag->SetCapacity(48);
			ToLogService("map", "GetGuildBank succeeded: empty bank payload initialized default capacity. guild_id={}", guildid);
			return true;
		}
		if (String2KitbagData(bag, bankPayload)){
			ToLogService("map", "GetGuildBank succeeded: bank payload loaded. guild_id={}, payload_length={}", guildid, bankPayload.length());
			return true;
		}
		ToLogService("map", "GetGuildBank failed: String2KitbagData rejected payload. guild_id={}, payload_length={}", guildid, bankPayload.length());
		return false;
	}
	ToLogService("map", "GetGuildBank failed: lookup returned unexpected row-count. guild_id={}, row_count={}", guildid, rows.size());
	return false;
}

int CTableGuild::GetGuildLeaderID(uLong guildid){
	ToLogService("common", "CTableGuild::GetGuildLeaderID requested. guild_id={}", guildid);
	string buf[3];
	char filter[80];
	const char*param = "leader_id";
	if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "guild_id =%d", guildid) < 0)
	{
		ToLogService("map", "GetGuildLeaderID failed: filter build overflow. guild_id={}", guildid);
		return 0;
	}
	int	 l_retrow = 0;
	bool l_ret = _get_row(buf, 1, param, filter, &l_retrow);
	if (l_retrow == 1)
	{
		try {
			const int leaderId = std::stoi(buf[0]);
			ToLogService("map", "GetGuildLeaderID succeeded. guild_id={}, leader_id={}", guildid, leaderId);
			return leaderId;
		} catch (...) {
			ToLogService("map", "GetGuildLeaderID failed: leader_id conversion rejected. guild_id={}, raw_value={}", guildid, buf[0]);
			return 0;
		}
	}
	ToLogService("map", "GetGuildLeaderID failed: lookup returned unexpected row-count. guild_id={}, get_row_result={}, affected_rows={}", guildid, l_ret ? 1 : 0, l_retrow);
	return 0;
}

bool CTableGuild::UpdateGuildBank(uLong guildid, CKitbag * bag){
	ToLogService("common", "CTableGuild::UpdateGuildBank requested. guild_id={}, has_bag={}", guildid, bag ? 1 : 0);
	if (!bag)
	{
		ToLogService("map", "UpdateGuildBank failed: null bag. guild_id={}", guildid);
		return false;
	}
	char sql[SQL_MAXLEN];
	char bagStr[defKITBAG_DATA_STRING_LEN] = {};
	if (KitbagData2String(bag, bagStr, defKITBAG_DATA_STRING_LEN)){
		if (_snprintf_s(sql, sizeof(sql), _TRUNCATE, "update guild set bank = ? where guild_id = ?") < 0)
		{
			ToLogService("map", "UpdateGuildBank failed: SQL build overflow. guild_id={}, payload_length={}", guildid, strlen(bagStr));
			return false;
		}

		std::lock_guard<std::recursive_mutex> dbLock(_db->connection_mutex());
		ScopedSqlStatement stmt(_hdbc);
		SQLHSTMT hstmt = stmt.get();
		SQLRETURN l_sqlret = stmt.AllocResult();
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(_hdbc, SQL_HANDLE_DBC, l_sqlret);
			ToLogService("map", "UpdateGuildBank failed: statement allocation rejected. guild_id={}, exec_result={}", guildid, static_cast<int>(l_sqlret));
			return false;
		}

		bool updateOk = false;
		SQLLEN affectedRows = 0;
		SQLLEN bagLen = static_cast<SQLLEN>(strlen(bagStr));
		SQLINTEGER guildIDParam = static_cast<SQLINTEGER>(guildid);
		SQLLEN guildIDInd = 0;
		do
		{
			l_sqlret = stmt.SetQueryTimeout();
			if (!SQL_SUCCEEDED(l_sqlret))
			{
				handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, sql);
				break;
			}

			l_sqlret = SQLPrepare(hstmt, reinterpret_cast<SQLCHAR*>(sql), SQL_NTS);
			if (!SQL_SUCCEEDED(l_sqlret))
			{
				handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, sql);
				break;
			}

			l_sqlret = SQLBindParameter(hstmt, 1, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_VARCHAR,
				static_cast<SQLULEN>(bagLen), 0, bagStr, static_cast<SQLLEN>(bagLen + 1), &bagLen);
			if (!SQL_SUCCEEDED(l_sqlret))
			{
				handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, sql);
				break;
			}

			l_sqlret = SQLBindParameter(hstmt, 2, SQL_PARAM_INPUT, SQL_C_SLONG, SQL_INTEGER,
				0, 0, &guildIDParam, 0, &guildIDInd);
			if (!SQL_SUCCEEDED(l_sqlret))
			{
				handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, sql);
				break;
			}

			l_sqlret = SQLExecute(hstmt);
			if (!SQL_SUCCEEDED(l_sqlret))
			{
				handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, sql);
				break;
			}

			l_sqlret = SQLRowCount(hstmt, &affectedRows);
			if (!SQL_SUCCEEDED(l_sqlret))
			{
				handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, sql);
				break;
			}

			updateOk = affectedRows == 1;
		} while (0);

		if (!updateOk){
			//this->rollback(); // dont think we need to rollback??
			ToLogService("map", "UpdateGuildBank failed: execute rejected. guild_id={}, exec_result={}, affected_rows={}", guildid, static_cast<int>(l_sqlret), static_cast<long long>(affectedRows));
			return false;
		}
		ToLogService("map", "UpdateGuildBank succeeded. guild_id={}, payload_length={}", guildid, strlen(bagStr));
		return true;
	}
	ToLogService("map", "UpdateGuildBank failed: KitbagData2String rejected payload. guild_id={}", guildid);
	return false;
}

bool CTableGuild::UpdateGuildBankAndLog(uLong guildid, CKitbag* bag, const std::vector<BankLog>& log)
{
	ToLogService("common", "CTableGuild::UpdateGuildBankAndLog requested. guild_id={}, has_bag={}, log_count={}",
		guildid, bag ? 1 : 0, log.size());
	if (!bag)
	{
		ToLogService("map", "UpdateGuildBankAndLog failed: null bag. guild_id={}", guildid);
		return false;
	}

	std::lock_guard<std::recursive_mutex> dbLock(_db->connection_mutex());
	ScopedDbTransaction transaction(*this);
	if (!transaction.Begun())
	{
		ToLogService("map", "UpdateGuildBankAndLog failed: begin_tran rejected. guild_id={}", guildid);
		return false;
	}

	if (!UpdateGuildBank(guildid, bag))
	{
		ToLogService("map", "UpdateGuildBankAndLog failed: bank update rejected. guild_id={}", guildid);
		return false;
	}
	if (!SetGuildLog(log, guildid))
	{
		ToLogService("map", "UpdateGuildBankAndLog failed: bank log update rejected. guild_id={}", guildid);
		return false;
	}
	if (!transaction.Commit())
	{
		ToLogService("map", "UpdateGuildBankAndLog failed: commit_tran rejected. guild_id={}", guildid);
		return false;
	}

	ToLogService("map", "UpdateGuildBankAndLog succeeded. guild_id={}", guildid);
	return true;
}

bool CTableGuild::UpdateGuildBankAndAppendLog(uLong guildid, CKitbag* bag, const BankLog* logEntry)
{
	ToLogService("common", "CTableGuild::UpdateGuildBankAndAppendLog requested. guild_id={}, has_bag={}, has_log={}",
		guildid, bag ? 1 : 0, logEntry ? 1 : 0);
	if (!bag)
	{
		ToLogService("map", "UpdateGuildBankAndAppendLog failed: null bag. guild_id={}", guildid);
		return false;
	}

	std::lock_guard<std::recursive_mutex> dbLock(_db->connection_mutex());
	ScopedDbTransaction transaction(*this);
	if (!transaction.Begun())
	{
		ToLogService("map", "UpdateGuildBankAndAppendLog failed: begin_tran rejected. guild_id={}", guildid);
		return false;
	}

	std::vector<BankLog> logs = GetGuildLog(guildid);
	if (logEntry)
		logs.push_back(*logEntry);

	if (!UpdateGuildBank(guildid, bag))
	{
		ToLogService("map", "UpdateGuildBankAndAppendLog failed: bank update rejected. guild_id={}", guildid);
		return false;
	}
	if (!SetGuildLog(logs, guildid))
	{
		ToLogService("map", "UpdateGuildBankAndAppendLog failed: bank log update rejected. guild_id={}", guildid);
		return false;
	}
	if (!transaction.Commit())
	{
		ToLogService("map", "UpdateGuildBankAndAppendLog failed: commit_tran rejected. guild_id={}", guildid);
		return false;
	}

	ToLogService("map", "UpdateGuildBankAndAppendLog succeeded. guild_id={}", guildid);
	return true;
}

bool CTableGuild::UpdateGuildBankGold(int guildID, int money){
	ToLogService("common", "CTableGuild::UpdateGuildBankGold requested. guild_id={}, money={}", guildID, money);
	char sql[SQL_MAXLEN];
	const long long delta = static_cast<long long>(money);
	if (delta == 0)
	{
		ToLogService("map", "UpdateGuildBankGold failed: zero delta. guild_id={}", guildID);
		return false;
	}

	const long long maxGuildGold = 9223372036854775807LL;
	if (delta > 0)
	{
		if (_snprintf_s(sql, sizeof(sql), _TRUNCATE,
			"update guild set gold = gold + %lld where guild_id = %d and gold <= %lld",
			delta, guildID, maxGuildGold - delta) < 0)
		{
			ToLogService("map", "UpdateGuildBankGold failed: SQL build overflow. guild_id={}, delta={}", guildID, money);
			return false;
		}
	}
	else if (_snprintf_s(sql, sizeof(sql), _TRUNCATE,
		"update guild set gold = gold - %lld where guild_id = %d and gold >= %lld",
		-delta, guildID, -delta) < 0)
	{
		ToLogService("map", "UpdateGuildBankGold failed: SQL build overflow. guild_id={}, delta={}", guildID, money);
		return false;
	}
	SQLRETURN l_sqlret = exec_sql_direct(sql);
	if (!DBOK(l_sqlret) || get_affected_rows() != 1){
		ToLogService("map", "UpdateGuildBankGold failed: execute rejected. guild_id={}, delta={}, exec_result={}, affected_rows={}", guildID, money, static_cast<int>(l_sqlret), get_affected_rows());
		return false;
	}
	ToLogService("map", "UpdateGuildBankGold succeeded. guild_id={}, delta={}", guildID, money);
	return true;
}

bool CTableGuild::UpdateGuildBankGoldAndLog(int guildID, int money, const std::vector<BankLog>& log)
{
	ToLogService("common", "CTableGuild::UpdateGuildBankGoldAndLog requested. guild_id={}, money={}, log_count={}",
		guildID, money, log.size());
	if (guildID <= 0 || money == 0)
	{
		ToLogService("map", "UpdateGuildBankGoldAndLog failed: invalid input. guild_id={}, money={}", guildID, money);
		return false;
	}

	std::lock_guard<std::recursive_mutex> dbLock(_db->connection_mutex());
	ScopedDbTransaction transaction(*this);
	if (!transaction.Begun())
	{
		ToLogService("map", "UpdateGuildBankGoldAndLog failed: begin_tran rejected. guild_id={}", guildID);
		return false;
	}

	if (!UpdateGuildBankGold(guildID, money))
	{
		ToLogService("map", "UpdateGuildBankGoldAndLog failed: gold update rejected. guild_id={}, delta={}", guildID, money);
		return false;
	}
	if (!SetGuildLog(log, guildID))
	{
		ToLogService("map", "UpdateGuildBankGoldAndLog failed: bank log update rejected. guild_id={}", guildID);
		return false;
	}
	if (!transaction.Commit())
	{
		ToLogService("map", "UpdateGuildBankGoldAndLog failed: commit_tran rejected. guild_id={}", guildID);
		return false;
	}

	ToLogService("map", "UpdateGuildBankGoldAndLog succeeded. guild_id={}, delta={}", guildID, money);
	return true;
}

bool CTableGuild::UpdateGuildBankGoldAndAppendLog(int guildID, int money, const BankLog& logEntry)
{
	ToLogService("common", "CTableGuild::UpdateGuildBankGoldAndAppendLog requested. guild_id={}, money={}",
		guildID, money);
	if (guildID <= 0 || money == 0)
	{
		ToLogService("map", "UpdateGuildBankGoldAndAppendLog failed: invalid input. guild_id={}, money={}", guildID, money);
		return false;
	}

	std::lock_guard<std::recursive_mutex> dbLock(_db->connection_mutex());
	ScopedDbTransaction transaction(*this);
	if (!transaction.Begun())
	{
		ToLogService("map", "UpdateGuildBankGoldAndAppendLog failed: begin_tran rejected. guild_id={}", guildID);
		return false;
	}

	std::vector<BankLog> logs = GetGuildLog(guildID);
	logs.push_back(logEntry);

	if (!UpdateGuildBankGold(guildID, money))
	{
		ToLogService("map", "UpdateGuildBankGoldAndAppendLog failed: gold update rejected. guild_id={}, delta={}", guildID, money);
		return false;
	}
	if (!SetGuildLog(logs, guildID))
	{
		ToLogService("map", "UpdateGuildBankGoldAndAppendLog failed: bank log update rejected. guild_id={}", guildID);
		return false;
	}
	if (!transaction.Commit())
	{
		ToLogService("map", "UpdateGuildBankGoldAndAppendLog failed: commit_tran rejected. guild_id={}", guildID);
		return false;
	}

	ToLogService("map", "UpdateGuildBankGoldAndAppendLog succeeded. guild_id={}, delta={}", guildID, money);
	return true;
}

unsigned long long CTableGuild::GetGuildBankGold(uLong guildid){
	char sql[SQL_MAXLEN];
	if (_snprintf_s(sql, sizeof(sql), _TRUNCATE, "select gold from %s where guild_id = %d", _get_table(), guildid) < 0)
	{
		ToLogService("map", "GetGuildBankGold failed: SQL build overflow. guild_id={}", guildid);
		return 0;
	}
	std::vector<std::vector<std::string> > rows;
	if (getalldata(sql, rows) && rows.size() == 1 && !rows[0].empty()){
		unsigned long long gold = 0;
		if (TryParseSqlUnsignedLongLongLiteral(rows[0][0].c_str(), gold))
		{
			ToLogService("map", "GetGuildBankGold succeeded. guild_id={}, gold={}", guildid, gold);
			return gold;
		}
		else
		{
			ToLogService("map", "GetGuildBankGold failed: gold conversion rejected. guild_id={}, raw_value={}", guildid, rows[0][0]);
			return 0;
		}
	}
	ToLogService("map", "GetGuildBankGold failed: lookup returned unexpected row-count. guild_id={}, row_count={}", guildid, rows.size());
	return false;
}

std::vector<CTableGuild::BankLog> CTableGuild::GetGuildLog(uLong guildid) {
	string buf[1];
	string logList[1024]; //Max number of strings (1 log = 5 strings)
	std::vector<CTableGuild::BankLog> logs;

	char filter[SQL_MAXLEN];
	const char* param = "banklog";
	if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "guild_id =%d", guildid) < 0)
	{
		ToLogService("map", "GetGuildLog failed: filter build overflow. guild_id={}", guildid);
		return logs;
	}
	int	 l_retrow = 0;
	bool l_ret = _get_row(buf, 1, param, filter, &l_retrow);
	if (l_retrow == 1) {
		ToLogService("map", "GetGuildLog loaded raw payload. guild_id={}, payload_length={}", guildid, buf[0].length());

		int n = Util_ResolveTextLine(buf[0].c_str(), logList,1024, '-', ';');
		ToLogService("map", "GetGuildLog resolved payload lines. guild_id={}, token_count={}", guildid, n);
		if (n % 5 != 0)
		{
			ToLogService("map", "GetGuildLog ignored malformed trailing tokens. guild_id={}, token_count={}, trailing_tokens={}",
				guildid, n, n % 5);
		}
		int i = 0;
		while(i + 4 < n){
				BankLog p;
				int type = 0;
				int timeValue = 0;
				int parameter = 0;
				int quantity = 0;
				int userID = 0;
				if (!TryParseSqlIntLiteral(logList[i].c_str(), type) ||
					!TryParseSqlIntLiteral(logList[i + 1].c_str(), timeValue) ||
					!TryParseSqlIntLiteral(logList[i + 2].c_str(), parameter) ||
					!TryParseSqlIntLiteral(logList[i + 3].c_str(), quantity) ||
					!TryParseSqlIntLiteral(logList[i + 4].c_str(), userID))
				{
					ToLogService("map", "GetGuildLog skipped malformed entry. guild_id={}, token_index={}", guildid, i);
					i += 5;
					continue;
				}
				p.type = type;
				p.time = timeValue;
				p.parameter = parameter;
				p.quantity = quantity;
				p.userID = userID;
				logs.push_back(p);
				ToLogService("map", "GetGuildLog parsed entry. guild_id={}, entry_index={}, type={}, user_id={}", guildid, static_cast<int>(logs.size() - 1), p.type, p.userID);
				i += 5;
		}
	}else{
		ToLogService("map", "GetGuildLog failed: lookup returned unexpected row-count. guild_id={}, get_row_result={}, affected_rows={}", guildid, l_ret ? 1 : 0, l_retrow);
	}

	while (logs.size() > 200) {
		logs.erase(logs.begin());		// keep the newest 200 logs
		ToLogService("map", "GetGuildLog trimmed oldest entry at hard cap. guild_id={}, log_count={}", guildid, static_cast<int>(logs.size()));
	}

		ToLogService("map", LogLevel::Debug, "GetGuildLog succeeded. guild_id={}, log_count={}", guildid, static_cast<int>(logs.size()));
	return logs;
	}

bool CTableGuild::SetGuildLog(std::vector<BankLog> log, uLong guild_id) {
	ToLogService("common", "CTableGuild::SetGuildLog requested. guild_id={}, log_count={}", guild_id, log.size());
	char sql[SQL_MAXLEN];
	char data[8000];
	data[0] = '\0';
	ToLogService("map", "SetGuildLog started. guild_id={}, input_log_count={}", guild_id, static_cast<int>(log.size()));
	for (int i = 0; i < log.size(); i++) {
		const BankLog& logEntry = log.at(i);
		if (logEntry.userID == 0) {
			ToLogService("map", "SetGuildLog skipped entry with zero user id. guild_id={}, entry_index={}, type={}", guild_id, i, logEntry.type);
			continue;
		}
		const size_t usedLen = strnlen_s(data, sizeof(data));
		if (usedLen >= sizeof(data)) {
			ToLogService("map", "SetGuildLog failed: payload buffer is full. guild_id={}, entry_index={}, used_length={}", guild_id, i, usedLen);
			return false;
		}
		if (_snprintf_s(data + usedLen, sizeof(data) - usedLen, _TRUNCATE, "%d-%lld-%lld-%d-%d;",
			logEntry.type,
			static_cast<long long>(logEntry.time),
			static_cast<long long>(logEntry.parameter),
			logEntry.quantity,
			logEntry.userID) < 0)
		{
			data[usedLen] = '\0';
			ToLogService("map", "SetGuildLog failed: entry append overflow. guild_id={}, entry_index={}, used_length={}", guild_id, i, usedLen);
			return false;
		}
		ToLogService("map", "SetGuildLog appended entry. guild_id={}, entry_index={}, current_length={}", guild_id, i, strnlen_s(data, sizeof(data)));
	}
	if (data[0] == '\0')
	{
		ToLogService("map", "SetGuildLog prepared empty payload. guild_id={}", guild_id);
	}

	if (_snprintf_s(sql, sizeof(sql), _TRUNCATE, "update guild set banklog = ? where guild_id = ?") < 0)
	{
		ToLogService("map", "SetGuildLog failed: SQL build overflow. guild_id={}, payload_length={}", guild_id, strlen(data));
		return false;
	}

	std::lock_guard<std::recursive_mutex> dbLock(_db->connection_mutex());
	ScopedSqlStatement stmt(_hdbc);
	SQLHSTMT hstmt = stmt.get();
	SQLRETURN l_sqlret = stmt.AllocResult();
	if (!SQL_SUCCEEDED(l_sqlret))
	{
		handle_err(_hdbc, SQL_HANDLE_DBC, l_sqlret);
		ToLogService("map", "SetGuildLog failed: statement allocation rejected. guild_id={}, exec_result={}", guild_id, static_cast<int>(l_sqlret));
		return false;
	}

	bool updateOk = false;
	SQLLEN affectedRows = 0;
	SQLLEN dataLen = static_cast<SQLLEN>(strlen(data));
	SQLINTEGER guildIDParam = static_cast<SQLINTEGER>(guild_id);
	SQLLEN guildIDInd = 0;
	do
	{
		l_sqlret = stmt.SetQueryTimeout();
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, sql);
			break;
		}

		l_sqlret = SQLPrepare(hstmt, reinterpret_cast<SQLCHAR*>(sql), SQL_NTS);
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, sql);
			break;
		}

		l_sqlret = SQLBindParameter(hstmt, 1, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_VARCHAR,
			static_cast<SQLULEN>(dataLen), 0, data, static_cast<SQLLEN>(dataLen + 1), &dataLen);
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, sql);
			break;
		}

		l_sqlret = SQLBindParameter(hstmt, 2, SQL_PARAM_INPUT, SQL_C_SLONG, SQL_INTEGER,
			0, 0, &guildIDParam, 0, &guildIDInd);
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, sql);
			break;
		}

		l_sqlret = SQLExecute(hstmt);
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, sql);
			break;
		}

		l_sqlret = SQLRowCount(hstmt, &affectedRows);
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, sql);
			break;
		}

		updateOk = affectedRows == 1;
	} while (0);

	if (!updateOk) {
		ToLogService("map", "SetGuildLog failed: execute rejected. guild_id={}, exec_result={}, affected_rows={}", guild_id, static_cast<int>(l_sqlret), static_cast<long long>(affectedRows));
		return false;
	}
	ToLogService("map", "SetGuildLog succeeded. guild_id={}, payload_length={}", guild_id, strlen(data));
	return true;


}









bool CTableGuild::GetGuildInfo(CCharacter* pCha, uLong guildid )
{
	ToLogService("common", "CTableGuild::GetGuildInfo requested. has_character={}, guild_id={}", pCha ? 1 : 0, guildid);
	if (!pCha)
	{
		ToLogService("map", "GetGuildInfo failed: character context is null. guild_id={}", guildid);
		return false;
	}
	string buf[4];
	char filter[80];

	const char*param	="guild_name, motto";
	if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "guild_id =%d", guildid) < 0)
	{
		ToLogService("map", "GetGuildInfo failed: filter build overflow. guild_id={}", guildid);
		return false;
	}
	int	 l_retrow =0;
	bool l_ret = _get_row(buf, 2, param, filter, &l_retrow);
	if(l_retrow ==1)
	{
		pCha->SetGuildName( buf[0].c_str() );
		pCha->SetGuildMotto( buf[1].c_str() );
		ToLogService("map", "GetGuildInfo succeeded. character_name={}, guild_id={}, guild_name={}", pCha->GetName(), guildid, buf[0]);
		return true;
	}else
	{
		ToLogService("map", "GetGuildInfo failed: lookup returned unexpected row-count. character_name={}, guild_id={}, get_row_result={}, affected_rows={}", pCha ? pCha->GetName() : "<null>", guildid, l_ret ? 1 : 0, l_retrow);
		return false;
	}
}

bool CTableGuild::ListTryPlayer(CCharacter* pCha, char disband_days)
{
	CDbScratchScope dbScratchScope;
	ToLogService("common", "CTableGuild::ListTryPlayer requested. has_character={}, guild_id={}, disband_days={}",
		pCha ? 1 : 0, pCha ? pCha->GetValidGuildID() : 0, static_cast<int>(disband_days));
	bool ret = false;

	if(!pCha || !pCha->HasGuild())
	{
		ToLogService("map", "ListTryPlayer skipped: invalid guild context. character_present={}, has_guild={}", pCha ? 1 : 0, pCha && pCha->HasGuild() ? 1 : 0);
		return ret;
	}

	string buf[10];
	char filter[80];

	const char *sql_syntax = "g.guild_id, g.guild_name,g.motto, c.atorNome, g.member_total,g.exp, g.level";

	char param[500];
	if (strcpy_s(param, sizeof(param), sql_syntax) != 0)
	{
		ToLogService("map", "ListTryPlayer failed: sql syntax copy rejected. character_name={}, guild_id={}", pCha->GetName(), pCha->GetGuildID());
		return ret;
	}

	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE,
		"select %s from character c,guild g where g.leader_id =c.atorID and g.guild_id =%d",
		param, pCha->GetGuildID()) < 0)
	{
		ToLogService("map", "ListTryPlayer failed: guild summary filter build overflow. character_name={}, guild_id={}", pCha->GetName(), pCha->GetGuildID());
		return ret;
	}
	std::vector<std::vector<std::string> > guildSummaryRows;
	bool l_ret = getalldata(g_sql, guildSummaryRows);
	int	 l_retrow = static_cast<int>(guildSummaryRows.size());
	if(!l_ret || l_retrow != 1 || guildSummaryRows[0].size() < 7)
	{
		ToLogService("map", "ListTryPlayer failed: guild summary lookup rejected. character_name={}, guild_id={}, query_result={}, row_count={}", pCha->GetName(), pCha->GetGuildID(), l_ret ? 1 : 0, l_retrow);
		return ret;
	}
	for (int i = 0; i < 7; ++i)
	{
		buf[i] = guildSummaryRows[0][i];
	}
	//  :    
	net::msg::McGuildListTryPlayerMessage tryMsg;
	tryMsg.guildId = 0;
	try { tryMsg.guildId = static_cast<DWORD>(std::stol(buf[0])); } catch (...) { tryMsg.guildId = 0; }
	tryMsg.guildName = buf[1].c_str();
	tryMsg.motto = buf[2].c_str();
	tryMsg.leaderName = buf[3].c_str();
	try
	{
		tryMsg.memberTotal = std::stoi(buf[4]);
	}
	catch (...)
	{
		tryMsg.memberTotal = 0;
		ToLogService("map", "ListTryPlayer fallback: invalid member_total literal. character_name={}, guild_id={}, raw_member_total={}",
			pCha->GetName(), pCha->GetGuildID(), buf[4]);
	}
	tryMsg.maxMembers = g_Config.m_sGuildNum;
	tryMsg.exp = 0;
	try { tryMsg.exp = std::stoll(buf[5]); } catch (...) { tryMsg.exp = 0; }
	tryMsg.reserved = 0;
	tryMsg.level = 0;
	try { tryMsg.level = static_cast<DWORD>(std::stol(buf[6])); } catch (...) { tryMsg.level = 0; }
	ToLogService("map", "ListTryPlayer loaded guild summary. character_name={}, guild_id={}, guild_name={}, member_total={}", pCha->GetName(), tryMsg.guildId, tryMsg.guildName, tryMsg.memberTotal);

	sql_syntax =
		"select c.atorID,c.atorNome,c.job,c.degree\
			from character c\
			where (c.guild_stat =1 and c.guild_id = ? and c.delflag =0)\
		";
	char sql[SQL_MAXLEN];
	if (_snprintf_s(sql, sizeof(sql), _TRUNCATE, sql_syntax) < 0)
	{
		ToLogService("map", "ListTryPlayer failed: member list SQL build overflow. character_name={}, guild_id={}", pCha->GetName(), pCha->GetGuildID());
		return ret;
	}

	SQLRETURN sqlret = SQL_SUCCESS;
	std::lock_guard<std::recursive_mutex> dbLock(_db->connection_mutex());
	ScopedSqlStatement stmt(_hdbc);
	SQLHSTMT hstmt = stmt.get();

	try
	{
		sqlret = stmt.AllocResult();
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(_hdbc, SQL_HANDLE_DBC, sqlret);
			ToLogService("map", "ListTryPlayer failed: SQLAllocHandle rejected. character_name={}, guild_id={}, sql_result={}", pCha->GetName(), pCha->GetGuildID(), static_cast<int>(sqlret));
			throw 1;
		}

		sqlret = stmt.SetQueryTimeout();
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			ToLogService("map", "ListTryPlayer SQLSetStmtAttr failed. character_name={}, guild_id={}, sql_result={}", pCha->GetName(), pCha->GetGuildID(), static_cast<int>(sqlret));
			throw 2;
		}

		sqlret = SQLPrepare(hstmt, reinterpret_cast<SQLCHAR*>(sql), SQL_NTS);
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			ToLogService("map", "ListTryPlayer SQLPrepare returned non-success. character_name={}, guild_id={}, sql_result={}", pCha->GetName(), pCha->GetGuildID(), static_cast<int>(sqlret));
			throw 3;
		}

		SQLINTEGER guildIDParam = static_cast<SQLINTEGER>(pCha->GetGuildID());
		SQLLEN guildIDInd = 0;
		sqlret = SQLBindParameter(hstmt, 1, SQL_PARAM_INPUT, SQL_C_SLONG, SQL_INTEGER,
			0, 0, &guildIDParam, 0, &guildIDInd);
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			throw 4;
		}

		sqlret = SQLExecute(hstmt);
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			ToLogService("map", "ListTryPlayer SQLExecute returned non-success. character_name={}, guild_id={}, sql_result={}", pCha->GetName(), pCha->GetGuildID(), static_cast<int>(sqlret));
			throw 5;
		}

		SqlBigIntColumn atorIDCol;
		SqlTextColumn<MAX_DATALEN> nameCol;
		SqlTextColumn<MAX_DATALEN> jobCol;
		SqlIntColumn degreeCol;
		sqlret = SQLBindCol(hstmt, 1, SQL_C_SBIGINT, &atorIDCol.value, sizeof(atorIDCol.value), &atorIDCol.length);
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			throw 6;
		}
		sqlret = SQLBindCol(hstmt, 2, SQL_C_CHAR, nameCol.data(), nameCol.capacity(), &nameCol.length);
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			throw 7;
		}
		sqlret = SQLBindCol(hstmt, 3, SQL_C_CHAR, jobCol.data(), jobCol.capacity(), &jobCol.length);
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			throw 8;
		}
		sqlret = SQLBindCol(hstmt, 4, SQL_C_SLONG, &degreeCol.value, sizeof(degreeCol.value), &degreeCol.length);
		if (!SQL_SUCCEEDED(sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			throw 9;
		}

		for (;;)
		{
			sqlret = SQLFetch(hstmt);
			if (DBNODATA(sqlret))
			{
				break;
			}
			if (!DBOK(sqlret))
			{
				handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
				throw 10;
			}
			if (sqlret != SQL_SUCCESS)
				handle_err(hstmt, SQL_HANDLE_STMT, sqlret, sql);
			tryMsg.players.push_back({
				atorIDCol.isNull() ? 0 : static_cast<int64_t>(atorIDCol.value),
				nameCol.str(),
				jobCol.str(),
				degreeCol.isNull() ? 0 : static_cast<int64_t>(degreeCol.value)
			});
			ToLogService("map", "ListTryPlayer parsed member entry. character_name={}, guild_id={}, player_count={}", pCha->GetName(), pCha->GetGuildID(), static_cast<int>(tryMsg.players.size()));
		}

		auto l_wpk = net::msg::serialize(tryMsg);
		pCha->ReflectINFof(pCha, l_wpk);
		ToLogService("map", "ListTryPlayer dispatched member list. character_name={}, guild_id={}, player_count={}", pCha->GetName(), pCha->GetGuildID(), static_cast<int>(tryMsg.players.size()));

		ret = true;
		ToLogService("map", "ListTryPlayer succeeded. character_name={}, guild_id={}, disband_days={}", pCha->GetName(), pCha->GetGuildID(), static_cast<int>(disband_days));
	}catch(int&e)
	{
		//LG("", "ODBC %d\n",e);
		ToLogService("common", "consult apply consortia process memeberODBC interface transfer error,position ID:{}",e);
		ToLogService("map", "ListTryPlayer caught ODBC exception. character_name={}, guild_id={}, position_id={}", pCha->GetName(), pCha->GetGuildID(), e);
	}catch (...)
	{
		//LG("", "Unknown Exception raised when list all guilds\n");
		ToLogService("common", "Unknown Exception raised when list all guilds");
		ToLogService("map", "ListTryPlayer caught unknown exception. character_name={}, guild_id={}", pCha->GetName(), pCha->GetGuildID());
	}

	return ret;
}
bool CTableGuild::Approve(CCharacter* pCha, uLong chaid)
{
	CDbScratchScope dbScratchScope;
	ToLogService("common", "CTableGuild::Approve requested. has_character={}, approver_guild_id={}, target_cha_id={}",
		pCha ? 1 : 0, pCha ? pCha->GetValidGuildID() : 0, chaid);
	if(!pCha || !pCha->HasGuild())
	{
		ToLogService("map", "Guild Approve skipped: invalid guild context. character_present={}, has_guild={}, target_id={}", pCha ? 1 : 0, pCha && pCha->HasGuild() ? 1 : 0, chaid);
		return false;
	}

	string buf[3];
	char filter[80];
	
	const char*param	="c.atorID";
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE,
		"select %s from character c where c.atorID =%d and c.guild_id =%d and c.guild_permission & %d =%d",
		param,
		pCha->GetID(), pCha->GetGuildID(), emGldPermRecruit, emGldPermRecruit) < 0)
	{
		ToLogService("map", "Guild Approve failed: permission filter build overflow. character_name={}, guild_id={}, target_id={}", pCha->GetName(), pCha->GetGuildID(), chaid);
		return false;
	}
	int retrow =0;
	std::vector<std::vector<std::string> > permissionRows;
	bool l_ret = getalldata(g_sql, permissionRows);
	retrow = static_cast<int>(permissionRows.size());
	if(!l_ret)
	{
		//pCha->SystemNotice(".");
		pCha->SystemNotice(RES_STRING(GM_GAMEDB_CPP_00043));
		ToLogService("map", "Guild Approve failed: permission lookup rejected. character_name={}, guild_id={}, target_id={}", pCha->GetName(), pCha->GetGuildID(), chaid);
		return false;
	}
	if(!retrow)
	{
		//pCha->SystemNotice("");
		pCha->SystemNotice(RES_STRING(GM_GAMEDB_CPP_00044));
		ToLogService("map", "Guild Approve rejected: recruiter permission row missing. character_name={}, guild_id={}, target_id={}", pCha->GetName(), pCha->GetGuildID(), chaid);
		return false;
	}

	// 
	if( !begin_tran() )
	{
		//pCha->SystemNotice( "!" );
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00045) );
		ToLogService("map", "Guild Approve failed: begin_tran rejected. character_name={}, guild_id={}, target_id={}", pCha->GetName(), pCha->GetGuildID(), chaid);
		return false;
	}

	char sql[SQL_MAXLEN];
	if (_snprintf_s(sql, sizeof(sql), _TRUNCATE,
		"update guild\
					set try_total =try_total -1,\
						member_total =member_total +1\
						where guild_id =%d and member_total <%d and try_total > 0",
		pCha->GetGuildID(), g_Config.m_sGuildNum) < 0)
	{
		this->rollback();
		pCha->SystemNotice(RES_STRING(GM_GAMEDB_CPP_00046));
		ToLogService("map", "Guild Approve failed: guild counter SQL build overflow. character_name={}, guild_id={}, target_id={}", pCha->GetName(), pCha->GetGuildID(), chaid);
		return false;
	}
	SQLRETURN l_sqlret =exec_sql_direct(sql);
	if( !DBOK( l_sqlret ) || get_affected_rows() != 1 )
	{
		this->rollback();
		//pCha->SystemNotice( "!" );
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00046) );
		ToLogService("map", "Guild Approve failed: guild counter update rejected. character_name={}, guild_id={}, target_id={}, exec_result={}, affected_rows={}", pCha->GetName(), pCha->GetGuildID(), chaid, static_cast<int>(l_sqlret), get_affected_rows());
		return false;
	}

	if (_snprintf_s(sql, sizeof(sql), _TRUNCATE,
		"update character set guild_stat =0,guild_permission =%d\
						where atorID =%d and guild_id =%d and guild_stat =1 and delflag =0",
		emGldPermDefault, chaid, pCha->GetGuildID()) < 0)
	{
		this->rollback();
		pCha->SystemNotice(RES_STRING(GM_GAMEDB_CPP_00046));
		ToLogService("map", "Guild Approve failed: target update SQL build overflow. character_name={}, guild_id={}, target_id={}", pCha->GetName(), pCha->GetGuildID(), chaid);
		return false;
	}
	l_sqlret =exec_sql_direct(sql);
	if( !DBOK( l_sqlret ) || get_affected_rows() != 1 )
	{
		this->rollback();
		//pCha->SystemNotice( "!" );
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00046) );
		ToLogService("map", "Guild Approve failed: target update rejected. character_name={}, guild_id={}, target_id={}, exec_result={}, affected_rows={}", pCha->GetName(), pCha->GetGuildID(), chaid, static_cast<int>(l_sqlret), get_affected_rows());
		return false;
	}

	if( !commit_tran() )
	{
		this->rollback();
		//pCha->SystemNotice( "!" );
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00046) );
		ToLogService("map", "Guild Approve failed: commit_tran rejected. character_name={}, guild_id={}, target_id={}", pCha->GetName(), pCha->GetGuildID(), chaid);
		return false;
	}

	//  :   (- MM)
	auto l_wpk = net::msg::serialize(net::msg::MmGuildApproveMessage{(int64_t)chaid, pCha->GetGuildID(), pCha->GetValidGuildName(), pCha->GetValidGuildMotto()});
	pCha->ReflectINFof(pCha,l_wpk);

	//  :   (GameServerGroup)
	l_wpk = net::msg::serialize(net::msg::GmGuildApproveMessage{(int64_t)chaid});
	pCha->ReflectINFof(pCha,l_wpk);

	const std::string cha_name = game_db.GetChaNameByID(chaid);

	char msg[SQL_MAXLEN];
	if (_snprintf_s(msg, sizeof(msg), _TRUNCATE, "%s has been accepted to the guild!", cha_name.c_str()) < 0)
	{
		msg[0] = '\0';
	}
	DWORD guildID = pCha->GetGuildID();
	g_pGameApp->GuildNotice(guildID, msg);
	ToLogService("map", "Guild Approve succeeded. character_name={}, guild_id={}, target_id={}, target_name={}", pCha->GetName(), guildID, chaid, cha_name);

	return true;
}
bool CTableGuild::Reject(CCharacter* pCha, uLong chaid)
{
	CDbScratchScope dbScratchScope;
	ToLogService("common", "CTableGuild::Reject requested. has_character={}, rejector_guild_id={}, target_cha_id={}",
		pCha ? 1 : 0, pCha ? pCha->GetValidGuildID() : 0, chaid);
	if (!pCha || !pCha->HasGuild())
	{
		ToLogService("map", "Guild Reject skipped: invalid guild context. character_present={}, has_guild={}, target_id={}", pCha ? 1 : 0, pCha && pCha->HasGuild() ? 1 : 0, chaid);
		return false;
	}
	//printf_s("Reject %lu", chaid);
	string buf[3];
	char filter[80];

	const char* param = "c.atorID";
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE,
		"select %s from character c where c.atorID =%d and c.guild_id =%d and c.guild_permission & %d =%d",
		param,
		pCha->GetID(), pCha->GetGuildID(), emGldPermRecruit, emGldPermRecruit) < 0)
	{
		ToLogService("map", "Guild Reject failed: permission filter build overflow. character_name={}, guild_id={}, target_id={}", pCha->GetName(), pCha->GetGuildID(), chaid);
		return false;
	}
	int retrow = 0;
	std::vector<std::vector<std::string> > permissionRows;
	bool l_ret = getalldata(g_sql, permissionRows);
	retrow = static_cast<int>(permissionRows.size());
	if (!l_ret)
	{
		//pCha->SystemNotice(".");
		pCha->SystemNotice(RES_STRING(GM_GAMEDB_CPP_00047));
		ToLogService("map", "Guild Reject failed: permission lookup rejected. character_name={}, guild_id={}, target_id={}", pCha->GetName(), pCha->GetGuildID(), chaid);
		return false;
	}
	if (!retrow)
	{
		//pCha->SystemNotice(".");
		pCha->SystemNotice(RES_STRING(GM_GAMEDB_CPP_00048));
		ToLogService("map", "Guild Reject rejected: recruiter permission row missing. character_name={}, guild_id={}, target_id={}", pCha->GetName(), pCha->GetGuildID(), chaid);
		return false;
	}

	// 
	if (!begin_tran())
	{
		//pCha->SystemNotice( "!" );
		pCha->SystemNotice(RES_STRING(GM_GAMEDB_CPP_00045));
		ToLogService("map", "Guild Reject failed: begin_tran rejected. character_name={}, guild_id={}, target_id={}", pCha->GetName(), pCha->GetGuildID(), chaid);
		return false;
	}

	char sql[SQL_MAXLEN];
	if (_snprintf_s(sql, sizeof(sql), _TRUNCATE,
		"update character set guild_id =0 ,guild_stat =0,guild_permission =0\
						where atorID =%d and guild_id =%d and guild_stat =1",
		chaid, pCha->GetGuildID()) < 0)
	{
		this->rollback();
		pCha->SystemNotice(RES_STRING(GM_GAMEDB_CPP_00049));
		ToLogService("map", "Guild Reject failed: target reset SQL build overflow. character_name={}, guild_id={}, target_id={}", pCha->GetName(), pCha->GetGuildID(), chaid);
		return false;
	}
	SQLRETURN l_sqlret = exec_sql_direct(sql);
	if (!DBOK(l_sqlret) || get_affected_rows() != 1)
	{
		this->rollback();
		//pCha->SystemNotice( "!!" );
		//printf_s("Reject %lu failed ", chaid);
		pCha->SystemNotice(RES_STRING(GM_GAMEDB_CPP_00049));
		ToLogService("map", "Guild Reject failed: target reset rejected. character_name={}, guild_id={}, target_id={}, exec_result={}, affected_rows={}", pCha->GetName(), pCha->GetGuildID(), chaid, static_cast<int>(l_sqlret), get_affected_rows());
		return false;
	}

	if (_snprintf_s(sql, sizeof(sql), _TRUNCATE, "update guild set try_total =try_total -1 where guild_id =%d and try_total > 0",
		pCha->GetGuildID()) < 0)
	{
		this->rollback();
		pCha->SystemNotice(RES_STRING(GM_GAMEDB_CPP_00049));
		ToLogService("map", "Guild Reject failed: try_total decrement SQL build overflow. character_name={}, guild_id={}, target_id={}", pCha->GetName(), pCha->GetGuildID(), chaid);
		return false;
	}
	l_sqlret = exec_sql_direct(sql);
	if (!DBOK(l_sqlret) || get_affected_rows() != 1)
	{
		this->rollback();
		//pCha->SystemNotice( "!!" );
		pCha->SystemNotice(RES_STRING(GM_GAMEDB_CPP_00049));
		ToLogService("map", "Guild Reject failed: try_total decrement rejected. character_name={}, guild_id={}, target_id={}, exec_result={}, affected_rows={}", pCha->GetName(), pCha->GetGuildID(), chaid, static_cast<int>(l_sqlret), get_affected_rows());
		return false;
	}

	if (!commit_tran())
	{
		this->rollback();
		//pCha->SystemNotice( "!!" );
		pCha->SystemNotice(RES_STRING(GM_GAMEDB_CPP_00049));
		ToLogService("map", "Guild Reject failed: commit_tran rejected. character_name={}, guild_id={}, target_id={}", pCha->GetName(), pCha->GetGuildID(), chaid);
		return false;
	}

	//  :   (- MM)
	auto l_wpk = net::msg::serialize(net::msg::MmGuildRejectMessage{(int64_t)chaid, pCha->GetGuildName()});
	pCha->ReflectINFof(pCha, l_wpk);
	ToLogService("map", "Guild Reject succeeded. character_name={}, guild_id={}, target_id={}", pCha->GetName(), pCha->GetGuildID(), chaid);
	return true;
}
bool CTableGuild::Kick(CCharacter* pCha, uLong chaid)
{
	CDbScratchScope dbScratchScope;
	ToLogService("common", "CTableGuild::Kick requested. has_character={}, kicker_guild_id={}, target_cha_id={}",
		pCha ? 1 : 0, pCha ? pCha->GetValidGuildID() : 0, chaid);
	if(!pCha || !pCha->HasGuild())
	{
		ToLogService("map", "Guild Kick skipped: invalid guild context. character_present={}, has_guild={}, target_id={}", pCha ? 1 : 0, pCha && pCha->HasGuild() ? 1 : 0, chaid);
		return false;
	}

	string buf[3];
	char filter[80];

	const char*param	="c.atorID";
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE,
		"select %s from character c where c.atorID =%d and c.guild_id =%d and c.guild_permission & %d =%d",
		param,
		pCha->GetID(), pCha->GetGuildID(), emGldPermKick, emGldPermKick) < 0)
	{
		ToLogService("map", "Guild Kick failed: permission filter build overflow. character_name={}, guild_id={}, target_id={}", pCha->GetName(), pCha->GetGuildID(), chaid);
		return false;
	}
	int retrow =0;
	std::vector<std::vector<std::string> > permissionRows;
	bool l_ret = getalldata(g_sql, permissionRows);
	retrow = static_cast<int>(permissionRows.size());
	if(!l_ret)
	{
		//pCha->SystemNotice(".");
		pCha->SystemNotice(RES_STRING(GM_GAMEDB_CPP_00050));
		ToLogService("map", "Guild Kick failed: permission lookup rejected. character_name={}, guild_id={}, target_id={}", pCha->GetName(), pCha->GetGuildID(), chaid);
		return false;
	}
	if(!retrow)
	{
		//pCha->SystemNotice(".");
		pCha->SystemNotice(RES_STRING(GM_GAMEDB_CPP_00048));
		ToLogService("map", "Guild Kick rejected: kick permission row missing. character_name={}, guild_id={}, target_id={}", pCha->GetName(), pCha->GetGuildID(), chaid);
		return false;
	}

	if( chaid == pCha->GetID() )
	{
		//pCha->SystemNotice( "!" );
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00051) );
		ToLogService("map", "Guild Kick rejected: attempted self-kick. character_name={}, guild_id={}, target_id={}", pCha->GetName(), pCha->GetGuildID(), chaid);
		return false;
	}

	// 
	if( !begin_tran() )
	{
		//pCha->SystemNotice( "!" );
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00052)
 );
		ToLogService("map", "Guild Kick failed: begin_tran rejected. character_name={}, guild_id={}, target_id={}", pCha->GetName(), pCha->GetGuildID(), chaid);
		return false;
	}

	char sql[SQL_MAXLEN];
	if (_snprintf_s(sql, sizeof(sql), _TRUNCATE,
		"update character set guild_id =0 ,guild_stat =0,guild_permission =0\
						where atorID =%d and guild_id =%d and guild_stat =0 and\
								atorID not in(select leader_id from guild where guild_id =%d)",
		chaid, pCha->GetGuildID(), pCha->GetGuildID()) < 0)
	{
		this->rollback();
		pCha->SystemNotice(RES_STRING(GM_GAMEDB_CPP_00053));
		ToLogService("map", "Guild Kick failed: target reset SQL build overflow. character_name={}, guild_id={}, target_id={}", pCha->GetName(), pCha->GetGuildID(), chaid);
		return false;
	}
	SQLRETURN l_sqlret =exec_sql_direct(sql);
	if( !DBOK( l_sqlret ) || get_affected_rows() != 1 )
	{
		this->rollback();
		//pCha->SystemNotice( "!" );
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00053) );
		ToLogService("map", "Guild Kick failed: target reset rejected. character_name={}, guild_id={}, target_id={}, exec_result={}, affected_rows={}", pCha->GetName(), pCha->GetGuildID(), chaid, static_cast<int>(l_sqlret), get_affected_rows());
		return false;
	}

	if (_snprintf_s(sql, sizeof(sql), _TRUNCATE, "update guild set member_total =member_total -1 where guild_id =%d", pCha->GetGuildID()) < 0)
	{
		this->rollback();
		pCha->SystemNotice(RES_STRING(GM_GAMEDB_CPP_00053));
		ToLogService("map", "Guild Kick failed: member_total decrement SQL build overflow. character_name={}, guild_id={}, target_id={}", pCha->GetName(), pCha->GetGuildID(), chaid);
		return false;
	}
	l_sqlret = exec_sql_direct(sql);
	if( !DBOK( l_sqlret ) || get_affected_rows() != 1 )
	{
		this->rollback();
		//pCha->SystemNotice( "!" );
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00053) );
		ToLogService("map", "Guild Kick failed: member_total decrement rejected. character_name={}, guild_id={}, target_id={}, exec_result={}, affected_rows={}", pCha->GetName(), pCha->GetGuildID(), chaid, static_cast<int>(l_sqlret), get_affected_rows());
		return false;
	}

	if( !commit_tran() )
	{
		this->rollback();
		//pCha->SystemNotice( "!" );
        pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00053) );		
		ToLogService("map", "Guild Kick failed: commit_tran rejected. character_name={}, guild_id={}, target_id={}", pCha->GetName(), pCha->GetGuildID(), chaid);
		return false;
	}

	//  :    (- MM)
	auto l_wpk = net::msg::serialize(net::msg::MmGuildKickMessage{(int64_t)chaid, pCha->GetGuildName()});
	pCha->ReflectINFof(pCha,l_wpk);

	//  :    (GameServerGroup)
	l_wpk = net::msg::serialize(net::msg::GmGuildKickMessage{(int64_t)chaid});
	pCha->ReflectINFof(pCha,l_wpk);

	//  :      
	l_wpk = net::msg::serializeMcGuildKickCmd();
	pCha->ReflectINFof(pCha,l_wpk);
	ToLogService("map", "Guild Kick succeeded. character_name={}, guild_id={}, target_id={}", pCha->GetName(), pCha->GetGuildID(), chaid);

	return true;
}
bool CTableGuild::Leave(CCharacter* pCha)
{
	ToLogService("common", "CTableGuild::Leave requested. has_character={}, guild_id={}",
		pCha ? 1 : 0, pCha ? pCha->GetValidGuildID() : 0);
	if(!pCha || !pCha->HasGuild())
	{
		ToLogService("map", "Guild Leave skipped: invalid guild context. character_present={}, has_guild={}", pCha ? 1 : 0, pCha && pCha->HasGuild() ? 1 : 0);
		return false;
	}

	// 
	if( !begin_tran() )
	{
		//pCha->SystemNotice( "!" );
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00054) );
		ToLogService("map", "Guild Leave failed: begin_tran rejected. character_name={}, guild_id={}", pCha->GetName(), pCha->GetGuildID());
		return false;
	}

	char sql[SQL_MAXLEN];
	if (_snprintf_s(sql, sizeof(sql), _TRUNCATE,
		"update character set guild_id =0 ,guild_stat =0,guild_permission =0\
						where atorID =%d and guild_id =%d and guild_stat =0 and\
								atorID not in(select leader_id from guild where guild_id =%d)",
		pCha->GetID(), pCha->GetGuildID(), pCha->GetGuildID()) < 0)
	{
		this->rollback();
		pCha->SystemNotice(RES_STRING(GM_GAMEDB_CPP_00055));
		ToLogService("map", "Guild Leave failed: self reset SQL build overflow. character_name={}, guild_id={}", pCha->GetName(), pCha->GetGuildID());
		return false;
	}
	SQLRETURN l_sqlret =exec_sql_direct(sql);
	if( !DBOK( l_sqlret ) || get_affected_rows() != 1 )
	{
		this->rollback();
		//pCha->SystemNotice( "!" );
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00055) );
		ToLogService("map", "Guild Leave failed: self reset rejected. character_name={}, guild_id={}, exec_result={}, affected_rows={}", pCha->GetName(), pCha->GetGuildID(), static_cast<int>(l_sqlret), get_affected_rows());
		return false;
	}

	if (_snprintf_s(sql, sizeof(sql), _TRUNCATE, "update guild set member_total =member_total -1 where guild_id =%d", pCha->GetGuildID()) < 0)
	{
		this->rollback();
		pCha->SystemNotice(RES_STRING(GM_GAMEDB_CPP_00055));
		ToLogService("map", "Guild Leave failed: member_total decrement SQL build overflow. character_name={}, guild_id={}", pCha->GetName(), pCha->GetGuildID());
		return false;
	}
	l_sqlret = exec_sql_direct(sql);
	if( !DBOK( l_sqlret ) || get_affected_rows() != 1 )
	{
		this->rollback();
		//pCha->SystemNotice( "!" );
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00055) );
		ToLogService("map", "Guild Leave failed: member_total decrement rejected. character_name={}, guild_id={}, exec_result={}, affected_rows={}", pCha->GetName(), pCha->GetGuildID(), static_cast<int>(l_sqlret), get_affected_rows());
		return false;
	}

	if( !commit_tran() )
	{
		this->rollback();
		//pCha->SystemNotice( "!" );
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00055) );
		ToLogService("map", "Guild Leave failed: commit_tran rejected. character_name={}, guild_id={}", pCha->GetName(), pCha->GetGuildID());
		return false;
	}

	char msg[SQL_MAXLEN];
	if (_snprintf_s(msg, sizeof(msg), _TRUNCATE, "%s has left the guild!", pCha->GetName()) < 0)
	{
		msg[0] = '\0';
	}
	DWORD guildID = pCha->GetGuildID();
	g_pGameApp->GuildNotice(guildID, msg);

	pCha->SetGuildID( 0 );
	pCha->SetGuildName( "" );
	pCha->SetGuildMotto( "" );
	pCha->SyncGuildInfo();
	//pCha->SystemNotice("!");
	pCha->SystemNotice(RES_STRING(GM_GAMEDB_CPP_00056));

	//  :    (GameServerGroup)
	auto l_wpk = net::msg::serializeGmGuildLeaveCmd();
	pCha->ReflectINFof(pCha,l_wpk);

	//  :      
	l_wpk = net::msg::serializeMcGuildLeaveCmd();
	pCha->ReflectINFof(pCha,l_wpk);
	ToLogService("map", "Guild Leave succeeded. character_name={}, former_guild_id={}", pCha->GetName(), guildID);
	return true;
}
bool CTableGuild::Disband(CCharacter* pCha,cChar *passwd)
{ 
	ToLogService("common", "CTableGuild::Disband requested. has_character={}, guild_id={}, has_password={}",
		pCha ? 1 : 0, pCha ? pCha->GetValidGuildID() : 0, (passwd && passwd[0]) ? 1 : 0);
	if(!pCha || !passwd || !pCha->HasGuild())
	{
		ToLogService("common", "Guild Disband skipped: invalid context. has_character={}, has_password={}, has_guild={}",
			pCha != nullptr, passwd != nullptr, pCha != nullptr ? pCha->HasGuild() : false);
		return false;
	}

	char sql[SQL_MAXLEN];
	if (_snprintf_s(sql, sizeof(sql), _TRUNCATE, "select challlevel from %s where guild_id = %d", _get_table(), pCha->GetValidGuildID()) < 0)
	{
		ToLogService("common", "Guild Disband failed: level SQL build overflow. guild_id={}", pCha->GetValidGuildID());
		return false;
	}
	std::vector<std::vector<std::string> > levelRows;
	if (!getalldata(sql, levelRows) || levelRows.size() != 1 || levelRows[0].empty())
	{
		ToLogService("common", "Guild Disband failed: level lookup row mismatch. guild_id={}, row_count={}",
			pCha->GetValidGuildID(), levelRows.size());
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00060) );
		return false;
	}
	int challLevel = 0;
	if (!TryParseSqlIntLiteral(levelRows[0][0].c_str(), challLevel))
	{
		ToLogService("common", "Guild Disband failed: malformed challlevel. guild_id={}, raw_value={}", pCha->GetValidGuildID(), levelRows[0][0]);
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00060) );
		return false;
	}
	if( challLevel > 0 )
	{
		ToLogService("common", "Guild Disband rejected: guild still owns challenge level. guild_id={}, chall_level={}",
			pCha->GetValidGuildID(), challLevel);
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00057) );
		return false;
	}
	if (_snprintf_s(sql, sizeof(sql), _TRUNCATE, "select challlevel from %s where challid = %d", _get_table(), pCha->GetValidGuildID()) < 0)
	{
		ToLogService("common", "Guild Disband failed: challenger SQL build overflow. guild_id={}", pCha->GetValidGuildID());
		return false;
	}
	std::vector<std::vector<std::string> > challengerRows;
	if (!getalldata(sql, challengerRows))
	{
		ToLogService("common", "Guild Disband failed: challenger lookup rejected. guild_id={}", pCha->GetValidGuildID());
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00058) );
		return false;
	}
	if( !challengerRows.empty() )
	{
		ToLogService("common", "Guild Disband rejected: guild is still challenged. guild_id={}, challenger_rows={}",
			pCha->GetValidGuildID(), challengerRows.size());
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00059) );
		return false;
	}

	if (_snprintf_s(sql, sizeof(sql), _TRUNCATE, "select passwd from %s where guild_id = %d", _get_table(), pCha->GetValidGuildID()) < 0)
	{
		ToLogService("common", "Guild Disband failed: password SQL build overflow. guild_id={}", pCha->GetValidGuildID());
		return false;
	}
	std::vector<std::vector<std::string> > passwordRows;
	if (!getalldata(sql, passwordRows) || passwordRows.size() != 1 || passwordRows[0].empty())
	{
		ToLogService("common", "Guild Disband failed: password lookup row mismatch. guild_id={}, row_count={}",
			pCha->GetValidGuildID(), passwordRows.size());
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00062) );
		return false;
	}
	const std::string storedPasswd = passwordRows[0][0];
	if (!VerifyGuildPassword(passwd, storedPasswd))
	{
		ToLogService("common", "Guild Disband rejected: password verifier mismatch. guild_id={}", pCha->GetValidGuildID());
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00062) );
		return false;
	}
	
	// 
	if( !begin_tran() )
	{
		ToLogService("common", "Guild Disband failed: begin_tran rejected. guild_id={}", pCha->GetValidGuildID());
		//pCha->SystemNotice( "!" );
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00061) );
		return false;
	}

	if (_snprintf_s(sql, sizeof(sql), _TRUNCATE,
		"update guild set level = 0, gold = 0,bank = '', motto ='',passwd ='',leader_id =0, exp =0,member_total =0,try_total =0 where guild_id = ? and passwd = ?") < 0)
	{
		ToLogService("common", "Guild Disband failed: guild reset SQL build overflow. guild_id={}", pCha->GetGuildID());
		this->rollback();
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00062) );
		return false;
	}

	std::lock_guard<std::recursive_mutex> dbLock(_db->connection_mutex());
	ScopedSqlStatement stmt(_hdbc);
	SQLHSTMT hstmt = stmt.get();
	SQLRETURN l_sqlret = stmt.AllocResult();
	if (!SQL_SUCCEEDED(l_sqlret))
	{
		handle_err(_hdbc, SQL_HANDLE_DBC, l_sqlret);
		ToLogService("common", "Guild Disband failed: guild reset statement allocation rejected. guild_id={}, exec_result={}",
			pCha->GetGuildID(), static_cast<int>(l_sqlret));
		this->rollback();
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00062) );
		return false;
	}

	bool resetOk = false;
	SQLLEN affectedRows = 0;
	SQLINTEGER guildIDParam = static_cast<SQLINTEGER>(pCha->GetGuildID());
	SQLLEN guildIDInd = 0;
	SQLLEN storedPasswdLen = static_cast<SQLLEN>(storedPasswd.length());
	do
	{
		l_sqlret = stmt.SetQueryTimeout();
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, sql);
			break;
		}

		l_sqlret = SQLPrepare(hstmt, reinterpret_cast<SQLCHAR*>(sql), SQL_NTS);
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, sql);
			break;
		}

		l_sqlret = SQLBindParameter(hstmt, 1, SQL_PARAM_INPUT, SQL_C_SLONG, SQL_INTEGER,
			0, 0, &guildIDParam, 0, &guildIDInd);
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, sql);
			break;
		}

		l_sqlret = SQLBindParameter(hstmt, 2, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_VARCHAR,
			static_cast<SQLULEN>(storedPasswdLen), 0, const_cast<char*>(storedPasswd.c_str()), static_cast<SQLLEN>(storedPasswdLen + 1), &storedPasswdLen);
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, sql);
			break;
		}

		l_sqlret = SQLExecute(hstmt);
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, sql);
			break;
		}

		l_sqlret = SQLRowCount(hstmt, &affectedRows);
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, sql);
			break;
		}

		resetOk = affectedRows == 1;
	} while (0);

	if( !resetOk )
	{
		ToLogService("common", "Guild Disband failed: guild reset rejected. guild_id={}, exec_result={}, affected_rows={}",
			pCha->GetGuildID(), static_cast<int>(l_sqlret), static_cast<long long>(affectedRows));
		this->rollback();
		//pCha->SystemNotice( "!" );
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00062) );
		return false;
	}

	if (_snprintf_s(sql, sizeof(sql), _TRUNCATE, "update character set guild_id =0 ,guild_stat =0,guild_permission =0 where guild_id =%d",
		pCha->GetGuildID()) < 0)
	{
		ToLogService("common", "Guild Disband failed: member reset SQL build overflow. guild_id={}", pCha->GetGuildID());
		this->rollback();
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00062) );
		return false;
	}
	l_sqlret = exec_sql_direct(sql);
	if( !DBOK( l_sqlret ) || get_affected_rows() < 1 )
	{
		ToLogService("common", "Guild Disband failed: member reset rejected. guild_id={}, exec_result={}, affected_rows={}",
			pCha->GetGuildID(), static_cast<int>(l_sqlret), get_affected_rows());
		this->rollback();
		//pCha->SystemNotice( "!" );
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00062) );
		return false;
	}

	if( !commit_tran() )
	{
		ToLogService("common", "Guild Disband failed: commit_tran rejected. guild_id={}", pCha->GetGuildID());
		this->rollback();
		//pCha->SystemNotice( "!" );
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00062) );
		return false;
	}
	pCha->guildPermission = 0;
	//  :   (GameServerGroup)
	auto l_wpk = net::msg::serializeGmGuildDisbandCmd();
	pCha->ReflectINFof(pCha,l_wpk);

	int guildID = pCha->GetGuildID();

	//  :   (- MM)
	l_wpk = net::msg::serialize(net::msg::MmGuildDisbandMessage{(int64_t)guildID});
	pCha->ReflectINFof(pCha,l_wpk);

	ToLogService("common", "Guild Disband succeeded. guild_id={}, character_id={}", guildID, pCha->GetID());
	return true;
}
bool CTableGuild::Motto(CCharacter* pCha,cChar *motto)
{
	ToLogService("common", "CTableGuild::Motto requested. has_character={}, guild_id={}, has_motto={}",
		pCha ? 1 : 0, pCha ? pCha->GetValidGuildID() : 0, (motto && motto[0]) ? 1 : 0);
	if(!pCha || !motto || !pCha->HasGuild())
	{
		return false;
	}

	char sql[SQL_MAXLEN];
	if (_snprintf_s(sql, sizeof(sql), _TRUNCATE, "update %s set motto = ? where guild_id = ?", _get_table()) < 0)
	{
		pCha->SystemNotice(RES_STRING(GM_GAMEDB_CPP_00063));
		ToLogService("common", "Guild Motto failed: prepared SQL build overflow. guild_id={}", pCha->GetGuildID());
		return false;
	}

	std::lock_guard<std::recursive_mutex> dbLock(_db->connection_mutex());
	ScopedSqlStatement stmt(_hdbc);
	SQLHSTMT hstmt = stmt.get();
	SQLRETURN l_sqlret = stmt.AllocResult();
	if (!SQL_SUCCEEDED(l_sqlret))
	{
		handle_err(_hdbc, SQL_HANDLE_DBC, l_sqlret);
		pCha->SystemNotice(RES_STRING(GM_GAMEDB_CPP_00063));
		return false;
	}

	bool updateOk = false;
	bool rowMismatch = false;
	SQLLEN mottoLen = static_cast<SQLLEN>(strlen(motto));
	SQLINTEGER guildIDParam = static_cast<SQLINTEGER>(pCha->GetGuildID());
	SQLLEN guildIDInd = 0;
	do
	{
		l_sqlret = stmt.SetQueryTimeout();
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, sql);
			break;
		}

		l_sqlret = SQLPrepare(hstmt, reinterpret_cast<SQLCHAR*>(sql), SQL_NTS);
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, sql);
			break;
		}

		l_sqlret = SQLBindParameter(hstmt, 1, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_VARCHAR,
			static_cast<SQLULEN>(mottoLen), 0, const_cast<char*>(motto), static_cast<SQLLEN>(mottoLen + 1), &mottoLen);
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, sql);
			break;
		}

		l_sqlret = SQLBindParameter(hstmt, 2, SQL_PARAM_INPUT, SQL_C_SLONG, SQL_INTEGER,
			0, 0, &guildIDParam, 0, &guildIDInd);
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, sql);
			break;
		}

		l_sqlret = SQLExecute(hstmt);
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, sql);
			break;
		}

		SQLLEN affectedRows = 0;
		l_sqlret = SQLRowCount(hstmt, &affectedRows);
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, sql);
			break;
		}

		if (affectedRows != 1)
		{
			rowMismatch = true;
			ToLogService("common", "Guild Motto failed: update affected unexpected row-count. guild_id={}, affected_rows={}",
				pCha->GetGuildID(), static_cast<long long>(affectedRows));
			break;
		}

		updateOk = true;
	} while (0);

	if(!updateOk)
	{
		//pCha->SystemNotice(".");
		pCha->SystemNotice(rowMismatch ? RES_STRING(GM_GAMEDB_CPP_00064) : RES_STRING(GM_GAMEDB_CPP_00063));
		return false;	//SQL
	}

	//  :    (- MM)
	auto l_wpk = net::msg::serialize(net::msg::MmGuildMottoMessage{(int64_t)pCha->GetGuildID(), motto});
	pCha->ReflectINFof(pCha,l_wpk);

	//  :    (GameServerGroup)
	l_wpk = net::msg::serialize(net::msg::GmGuildMottoMessage{motto});
	pCha->ReflectINFof(pCha,l_wpk);

	char msg[SQL_MAXLEN];
	if (_snprintf_s(msg, sizeof(msg), _TRUNCATE, "Guild Motto: %s", motto) < 0)
	{
		msg[0] = '\0';
	}

	DWORD guildID = pCha->GetGuildID();
	g_pGameApp->GuildNotice(guildID, msg);

	return true;
}

bool CTableGuild::GetGuildName(long lGuildID, std::string& strGuildName)
{
	ToLogService("common", "CTableGuild::GetGuildName requested. guild_id={}", lGuildID);
	char filter[80];

	const char*param	="guild_name";
	if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "guild_id =%d", lGuildID) < 0)
	{
		ToLogService("map", "GetGuildName failed: filter build overflow. guild_id={}", lGuildID);
		return false;
	}
	int	 l_retrow =0;
	const bool result = _get_row(&strGuildName, 1, param, filter, &l_retrow);
	if (result && l_retrow == 1)
	{
		ToLogService("map", "GetGuildName succeeded. guild_id={}, guild_name={}", lGuildID, strGuildName);
		return true;
	}
	ToLogService("map", "GetGuildName failed: lookup returned unexpected row-count. guild_id={}, get_row_result={}, affected_rows={}", lGuildID, result ? 1 : 0, l_retrow);
	return false;
}

bool CTableGuild::Leizhu( CCharacter* pCha, BYTE byLevel, DWORD dwMoney )
{
	ToLogService("common", "CTableGuild::Leizhu requested. has_character={}, guild_id={}, level={}, money={}",
		pCha ? 1 : 0, pCha ? pCha->GetValidGuildID() : 0, static_cast<int>(byLevel), dwMoney);
	if(!pCha || !pCha->HasGuild() || byLevel < 1 || byLevel > 3 )
	{
		ToLogService("common", "Guild Leizhu skipped: invalid context. has_character={}, has_guild={}, level={}, money={}",
			pCha != nullptr, pCha != nullptr ? pCha->HasGuild() : false, byLevel, dwMoney);
		return false;
	}

	if( dwMoney == 0 )
	{
		ToLogService("common", "Guild Leizhu rejected: zero money wager. guild_id={}, level={}",
			pCha->GetValidGuildID(), byLevel);
		//pCha->SystemNotice( "0!" );
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00065) );
		return false;
	}

	string buf[6];
	char filter[80];
	const char*param1	="guild_id, guild_name, challid, challmoney, leader_id, challstart";
	if( pCha->GetValidGuildID() > 0 )
	{
		if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "guild_id =%d", pCha->GetValidGuildID()) < 0)
		{
			ToLogService("common", "Guild Leizhu failed: self filter build overflow. guild_id={}", pCha->GetValidGuildID());
			return false;
		}
		int	 l_retrow =0;
		bool l_ret = _get_row(buf, 6, param1, filter, &l_retrow);
		if(l_retrow ==1)
		{
			int leaderId = 0;
			if (!TryParseSqlIntLiteral(buf[4].c_str(), leaderId) || leaderId <= 0)
			{
				ToLogService("common", "Guild Leizhu failed: invalid leader id literal. guild_id={}, raw_leader_id={}",
					pCha->GetValidGuildID(), buf[4]);
				return false;
			}
			ToLogService("common", "Guild Leizhu self guild tuple resolved. guild_id={}, character_id={}, leader_id={}, challenger_id={}, started={}",
				pCha->GetValidGuildID(), pCha->GetID(), leaderId, buf[2].c_str(), buf[5].c_str());
			if( pCha->GetID() == leaderId )
			{
				//
			}
			else
			{
				ToLogService("common", "Guild Leizhu rejected: caller is not guild leader. guild_id={}, character_id={}, leader_id={}",
					pCha->GetValidGuildID(), pCha->GetID(), leaderId);
				return false;
			}
		}
		else
		{
			ToLogService("common", "Guild Leizhu failed: self guild lookup row mismatch. guild_id={}, row_count={}, get_row_result={}",
				pCha->GetValidGuildID(), l_retrow, l_ret ? 1 : 0);
			//pCha->SystemNotice( "!!" );
			pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00066) );
			return false;
		}

		if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "challid =%d", pCha->GetValidGuildID()) < 0)
		{
			ToLogService("common", "Guild Leizhu failed: reverse lookup filter build overflow. guild_id={}", pCha->GetValidGuildID());
			return false;
		}
		l_ret = _get_row(buf, 6, param1, filter, &l_retrow);
		if(l_retrow >=1)
		{
			ToLogService("common", "Guild Leizhu rejected: guild already targeted by another challenge. guild_id={}, row_count={}, challenger_name={}",
				pCha->GetValidGuildID(), l_retrow, buf[1].c_str());
			//pCha->SystemNotice( "%s^_^!", buf[1].c_str() );
			pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00067), buf[1].c_str() );
			return false;
		}
		ToLogService("common", "Guild Leizhu reverse lookup clear. guild_id={}, row_count={}",
			pCha->GetValidGuildID(), l_retrow);
	}
	else
	{
		ToLogService("common", "Guild Leizhu skipped: invalid guild id. character_id={}", pCha->GetID());
		return false;
	}

	char sql[SQL_MAXLEN];
	char  szGuild[64];
	memset( szGuild, 0, 64 );
	DWORD dwGuildID = 0;
	DWORD dwChallID = 0;
	DWORD dwChallMoney = 0;
	const char*param	="guild_id, guild_name, challid, challmoney";
	if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "challlevel =%d", byLevel) < 0)
	{
		ToLogService("common", "Guild Leizhu failed: arena level filter build overflow. guild_id={}, level={}",
			pCha->GetValidGuildID(), byLevel);
		return false;
	}
	int	 l_retrow =0;
	bool l_ret = _get_row(buf, 4, param, filter, &l_retrow);
	if(l_retrow ==1)
	{
		ToLogService("common", "Guild Leizhu rejected: challenge level already occupied. guild_id={}, level={}, owner_name={}",
			pCha->GetValidGuildID(), byLevel, buf[1].c_str());
		//pCha->SystemNotice( "%s%d!", buf[1].c_str(), byLevel );
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00069), buf[1].c_str(), byLevel );
		return false;
	}
	else
	{
		const char*param1	="challlevel";
		if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "guild_id =%d", pCha->GetValidGuildID()) < 0)
		{
			ToLogService("common", "Guild Leizhu failed: own level filter build overflow. guild_id={}", pCha->GetValidGuildID());
			return false;
		}
		bool l_ret = _get_row(buf, 4, param1, filter, &l_retrow);
		if(l_retrow ==1)
		{
			int challLevel = 0;
			if (!TryParseSqlIntLiteral(buf[0].c_str(), challLevel) || challLevel < 0 || challLevel > UCHAR_MAX)
			{
				ToLogService("common", "Guild Leizhu failed: invalid challenge level literal. guild_id={}, raw_level={}",
					pCha->GetValidGuildID(), buf[0]);
				return false;
			}
			ToLogService("common", "Guild Leizhu own level resolved. guild_id={}, requested_level={}, current_level={}",
				pCha->GetValidGuildID(), byLevel, challLevel);
			if( challLevel > 0 )
			{
				ToLogService("common", "Guild Leizhu rejected: guild already owns challenge level. guild_id={}, current_level={}, requested_level={}",
					pCha->GetValidGuildID(), challLevel, byLevel);
				//pCha->SystemNotice( "%d!", challLevel );
				pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00070), challLevel );
				return false;
			}
		}
		else
		{
			ToLogService("common", "Guild Leizhu info: own level lookup non-single row. guild_id={}, row_count={}, get_row_result={}",
				pCha->GetValidGuildID(), l_retrow, l_ret ? 1 : 0);
		}

		DWORD dwMoneyArray[3] = { 5000000, 3000000, 1000000 };
		if( dwMoney < dwMoneyArray[byLevel-1] || !pCha->HasMoney( dwMoney ) )
		{
			ToLogService("common", "Guild Leizhu rejected: insufficient wager or balance. guild_id={}, level={}, offered_money={}, required_money={}, has_money={}",
				pCha->GetValidGuildID(), byLevel, dwMoney, dwMoneyArray[byLevel-1], pCha->HasMoney(dwMoney) ? 1 : 0);
			//pCha->SystemNotice( "%d%uG!", byLevel, dwMoneyArray[byLevel-1] );
			pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00071), byLevel, dwMoneyArray[byLevel-1] );
			return false;
		}

		ScopedDbTransaction transaction(*this);
		if( !transaction.Begun() )
		{
			ToLogService("common", "Guild Leizhu failed: begin_tran rejected. guild_id={}, level={}, money={}",
				pCha->GetValidGuildID(), byLevel, dwMoney);
			pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00068));
			return false;
		}

		if (_snprintf_s(sql, sizeof(sql), _TRUNCATE,
			"update guild set challid = 0, challstart = 0, challmoney = 0, challlevel = %d where guild_id =%d",
			byLevel, pCha->GetValidGuildID()) < 0)
		{
			ToLogService("common", "Guild Leizhu failed: self update SQL build overflow. guild_id={}, level={}",
				pCha->GetValidGuildID(), byLevel);
			transaction.Rollback();
			return false;
		}
		ToLogService("common", "Guild Leizhu info: applying self update for uncontested level. guild_id={}, level={}",
			pCha->GetValidGuildID(), byLevel);
		SQLRETURN l_sqlret =exec_sql_direct(sql);
		if( !DBOK( l_sqlret ) || get_affected_rows() != 1 )
		{
			ToLogService("common", "Guild Leizhu failed: self update rejected. guild_id={}, level={}, exec_result={}, affected_rows={}",
				pCha->GetValidGuildID(), byLevel, static_cast<int>(l_sqlret), get_affected_rows());
			transaction.Rollback();
			//LG( "", "!!ID = %d.%d", pCha->GetValidGuildID(), byLevel );
			ToLogService("common", "challenge consortia over,leizhu failed:update lost consortia data operater failed! consortiaID = {}.consortia level:{}", pCha->GetValidGuildID(), byLevel );
			return false;
		}

		if( !pCha->TakeMoney( RES_STRING(GM_GAMEDB_CPP_00073), dwMoney ) )
		{
			ToLogService("common", "Guild Leizhu failed: money deduction rejected before commit. guild_id={}, level={}, money={}",
				pCha->GetValidGuildID(), byLevel, dwMoney);
			transaction.Rollback();
			pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00071), byLevel, dwMoneyArray[byLevel-1] );
			return false;
		}

		if( !transaction.Commit() )
		{
			ToLogService("common", "Guild Leizhu failed: commit_tran rejected. guild_id={}, level={}",
				pCha->GetValidGuildID(), byLevel);
			pCha->AddMoney( "", dwMoney );
			transaction.Rollback();
			//pCha->SystemNotice( "!" );
			pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00072) );
			return false;
		}
		ToLogService("common", "Guild Leizhu commit completed. guild_id={}, level={}, money={}",
			pCha->GetValidGuildID(), byLevel, dwMoney);
		ToLogService("common", "Guild Leizhu info: money deducted and leader notified. guild_id={}, level={}, money={}",
			pCha->GetValidGuildID(), byLevel, dwMoney);
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00074), pCha->GetGuildName(), byLevel );
		ToLogService("common", "Guild Leizhu info: refreshing challenge list after level update. guild_id={}, level={}",
			pCha->GetValidGuildID(), byLevel);
		this->ListChallenge( pCha );		
	}
	ToLogService("common", "Guild Leizhu succeeded. guild_id={}, level={}, money={}",
		pCha->GetValidGuildID(), byLevel, dwMoney);
	return true;
}

bool CTableGuild::Challenge( CCharacter* pCha, BYTE byLevel, DWORD dwMoney )
{
	ToLogService("common", "CTableGuild::Challenge requested. has_character={}, guild_id={}, level={}, money={}",
		pCha ? 1 : 0, pCha ? pCha->GetValidGuildID() : 0, static_cast<int>(byLevel), dwMoney);
	if(!pCha || !pCha->HasGuild() || !pCha->GetPlayer() || byLevel < 1 || byLevel > 3 )
	{
		ToLogService("common", "Guild Challenge skipped: invalid context. has_character={}, has_guild={}, level={}, money={}",
			pCha != nullptr, pCha != nullptr ? pCha->HasGuild() : false, byLevel, dwMoney);
		return false;
	}

	if( dwMoney == 0 )
	{
		ToLogService("common", "Guild Challenge rejected: zero money wager. guild_id={}, level={}",
			pCha->GetValidGuildID(), byLevel);
		//pCha->SystemNotice( "0!" );
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00075) );
		return false;
	}

	string buf[6];
	char filter[80];
	const char*param1	="guild_id, guild_name, challid, challmoney, leader_id, challstart";
	if( pCha->GetValidGuildID() > 0 )
	{
		if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "guild_id =%d", pCha->GetValidGuildID()) < 0)
		{
			ToLogService("common", "Guild Challenge failed: self filter build overflow. guild_id={}", pCha->GetValidGuildID());
			return false;
		}
		int	 l_retrow =0;
		bool l_ret = _get_row(buf, 6, param1, filter, &l_retrow);
		if(l_retrow ==1)
		{
			int leaderId = 0;
			if (!TryParseSqlIntLiteral(buf[4].c_str(), leaderId) || leaderId <= 0)
			{
				ToLogService("common", "Guild Challenge failed: invalid leader id literal. guild_id={}, raw_leader_id={}",
					pCha->GetValidGuildID(), buf[4]);
				return false;
			}
			ToLogService("common", "Guild Challenge self guild tuple resolved. guild_id={}, character_id={}, leader_id={}, challenger_id={}, started={}",
				pCha->GetValidGuildID(), pCha->GetID(), leaderId, buf[2].c_str(), buf[5].c_str());
			if( pCha->GetID() == leaderId )
			{
				//
			}
			else
			{
				ToLogService("common", "Guild Challenge rejected: caller is not guild leader. guild_id={}, character_id={}, leader_id={}",
					pCha->GetValidGuildID(), pCha->GetID(), leaderId);
				return false;
			}
		}
		else
		{
			ToLogService("common", "Guild Challenge failed: self guild lookup row mismatch. guild_id={}, row_count={}",
				pCha->GetValidGuildID(), l_retrow);
			//pCha->SystemNotice( "!!" );
			pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00066));
			return false;
		}

		if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "challid =%d", pCha->GetValidGuildID()) < 0)
		{
			ToLogService("common", "Guild Challenge failed: reverse lookup filter build overflow. guild_id={}", pCha->GetValidGuildID());
			return false;
		}
		l_ret = _get_row(buf, 6, param1, filter, &l_retrow);
		if(l_retrow >=1)
		{
			ToLogService("common", "Guild Challenge rejected: guild already targeted by another challenge. guild_id={}, row_count={}, challenger_name={}",
				pCha->GetValidGuildID(), l_retrow, buf[1].c_str());
			//pCha->SystemNotice( "%s^_^!", buf[1].c_str() );
			pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00067), buf[1].c_str() );
			return false;
		}
		ToLogService("common", "Guild Challenge reverse lookup clear. guild_id={}, row_count={}",
			pCha->GetValidGuildID(), l_retrow);
	}
	else
	{
		ToLogService("common", "Guild Challenge skipped: invalid guild id. character_id={}", pCha->GetID());
		return false;
	}

	char sql[SQL_MAXLEN];
	char  szGuild[64];
	memset( szGuild, 0, 64 );
	DWORD dwGuildID = 0;
	DWORD dwChallID = 0;
	DWORD dwChallMoney = 0;
	const char*param	="guild_id, guild_name, challid, challmoney";
	if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "challlevel =%d", byLevel) < 0)
	{
		ToLogService("common", "Guild Challenge failed: arena level filter build overflow. guild_id={}, level={}",
			pCha->GetValidGuildID(), byLevel);
		return false;
	}
	int	 l_retrow =0;
	bool l_ret = _get_row(buf, 4, param, filter, &l_retrow);
	if(l_retrow ==1)
	{
		int parsedGuildID = 0;
		int parsedChallID = 0;
		int parsedChallMoney = 0;
		if (!TryParseSqlIntLiteral(buf[0].c_str(), parsedGuildID) || parsedGuildID <= 0 ||
			!TryParseSqlIntLiteral(buf[2].c_str(), parsedChallID) || parsedChallID < 0 ||
			!TryParseSqlIntLiteral(buf[3].c_str(), parsedChallMoney) || parsedChallMoney < 0)
		{
			ToLogService("common", "Guild Challenge failed: invalid defender tuple. level={}, raw_guild_id={}, raw_challenger_id={}, raw_money={}",
				byLevel, buf[0], buf[2], buf[3]);
			return false;
		}
		dwGuildID = static_cast<DWORD>(parsedGuildID);
		strncpy_s( szGuild, sizeof(szGuild), buf[1].c_str(), _TRUNCATE );
		dwChallID = static_cast<DWORD>(parsedChallID);
		dwChallMoney = static_cast<DWORD>(parsedChallMoney);
		ToLogService("common", "Guild Challenge defender tuple resolved. level={}, target_guild_id={}, target_name={}, previous_challenger_id={}, current_bid={}",
			byLevel, dwGuildID, szGuild, dwChallID, dwChallMoney);
	}else
	{
		ToLogService("common", "Guild Challenge info: no existing defender at level. guild_id={}, level={}, row_count={}, get_row_result={}",
			pCha->GetValidGuildID(), byLevel, l_retrow, l_ret ? 1 : 0);
		DWORD dwMoneyArray[3] = { 5000000, 3000000, 1000000 };
		if( dwMoney < dwMoneyArray[byLevel-1] || !pCha->HasMoney( dwMoney ) )
		{
			ToLogService("common", "Guild Challenge rejected: insufficient wager. guild_id={}, level={}, offered_money={}, required_money={}",
				pCha->GetValidGuildID(), byLevel, dwMoney, dwMoneyArray[byLevel-1]);
			//pCha->SystemNotice( "%d%uG!", byLevel, dwMoneyArray[byLevel-1] );
			pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00077), byLevel, dwMoneyArray[byLevel-1] );
			return false;
		}

		ScopedDbTransaction transaction(*this);
		if( !transaction.Begun() )
		{
			ToLogService("common", "Guild Challenge failed: fallback begin_tran rejected. guild_id={}, level={}, money={}",
				pCha->GetValidGuildID(), byLevel, dwMoney);
			pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00068));
			return false;
		}

		if (_snprintf_s(sql, sizeof(sql), _TRUNCATE,
			"update guild set challid = 0, challstart = 0, challmoney = 0, challlevel = %d where guild_id =%d",
			byLevel, pCha->GetValidGuildID()) < 0)
		{
			ToLogService("common", "Guild Challenge failed: fallback self update SQL build overflow. guild_id={}, level={}",
				pCha->GetValidGuildID(), byLevel);
			transaction.Rollback();
			return false;
		}
		SQLRETURN l_sqlret =exec_sql_direct(sql);
		if( !DBOK( l_sqlret ) || get_affected_rows() != 1 )
		{
			ToLogService("common", "Guild Challenge failed: fallback self update rejected. guild_id={}, level={}, exec_result={}, affected_rows={}",
				pCha->GetValidGuildID(), byLevel, static_cast<int>(l_sqlret), get_affected_rows());
			transaction.Rollback();
			//LG( "", "!!ID = %d.%d", pCha->GetValidGuildID(), byLevel );
			ToLogService("common", "challenge consortia over,leizhu failed:update lost consortia data operater failed! consortiaID = {}.consortia level:{}", pCha->GetValidGuildID(), byLevel );
			return false;
		}

		if( !pCha->TakeMoney( RES_STRING(GM_GAMEDB_CPP_00073), dwMoney ) )
		{
			ToLogService("common", "Guild Challenge failed: fallback money deduction rejected before commit. guild_id={}, level={}, money={}",
				pCha->GetValidGuildID(), byLevel, dwMoney);
			transaction.Rollback();
			pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00077), byLevel, dwMoneyArray[byLevel-1] );
			return false;
		}

		if( !transaction.Commit() )
		{
			ToLogService("common", "Guild Challenge failed: fallback commit_tran rejected. guild_id={}, level={}",
				pCha->GetValidGuildID(), byLevel);
			pCha->AddMoney( "", dwMoney );
			transaction.Rollback();
			//pCha->SystemNotice( "!" );
			pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00072) );
			return false;
		}
		ToLogService("common", "Guild Challenge fallback commit completed. guild_id={}, level={}, money={}",
			pCha->GetValidGuildID(), byLevel, dwMoney);
		ToLogService("common", "Guild Challenge fallback money deducted and notice prepared. guild_id={}, level={}, money={}",
			pCha->GetValidGuildID(), byLevel, dwMoney);
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00074), pCha->GetGuildName(), byLevel );
		ToLogService("common", "Guild Challenge fallback succeeded: no existing defender. guild_id={}, level={}, money={}",
			pCha->GetValidGuildID(), byLevel, dwMoney);
		ToLogService("common", "Guild Challenge fallback info: refreshing challenge list after fallback update. guild_id={}, level={}",
			pCha->GetValidGuildID(), byLevel);
		this->ListChallenge( pCha );
		return true;
	}

	BYTE byLvData = 0;
	const char*param2	="challlevel";
	if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "guild_id =%d", pCha->GetValidGuildID()) < 0)
	{
		ToLogService("common", "Guild Challenge failed: own level lookup filter build overflow. guild_id={}", pCha->GetValidGuildID());
		return false;
	}
	l_ret = _get_row(buf, 4, param2, filter, &l_retrow);
	if(l_retrow ==1)
	{
		int parsedLevel = 0;
		if (!TryParseSqlIntLiteral(buf[0].c_str(), parsedLevel) || parsedLevel < 0 || parsedLevel > UCHAR_MAX)
		{
			ToLogService("common", "Guild Challenge failed: invalid own challenge level literal. guild_id={}, raw_level={}",
				pCha->GetValidGuildID(), buf[0]);
			return false;
		}
		byLvData = static_cast<BYTE>(parsedLevel);
		ToLogService("common", "Guild Challenge own level resolved. guild_id={}, requested_level={}, current_level={}",
			pCha->GetValidGuildID(), byLevel, byLvData);
	}else
	{
		ToLogService("common", "Guild Challenge failed: own level lookup row mismatch. guild_id={}, row_count={}",
			pCha->GetValidGuildID(), l_retrow);
		//pCha->SystemNotice( "!" );
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00078) );
		return false;
	}

	if( dwGuildID == 0 )
	{
		ToLogService("common", "Guild Challenge rejected: target guild id resolved to zero. challenger_guild_id={}, level={}",
			pCha->GetValidGuildID(), byLevel);
		//pCha->SystemNotice( "!GID = %d, LV = %d", dwGuildID, byLevel );
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00079), dwGuildID, byLevel );
		return false;
	}

	if( byLvData != 0 && byLevel > byLvData )
	{
		ToLogService("common", "Guild Challenge rejected: requested level exceeds guild level. guild_id={}, requested_level={}, current_level={}",
			pCha->GetValidGuildID(), byLevel, byLvData);
		//pCha->SystemNotice( "!" );
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00080) );
		return false;
	}

	if( pCha->GetPlayer()->GetDBChaId() == dwChallID )
	{
		ToLogService("common", "Guild Challenge rejected: challenger already owns target slot. guild_id={}, target_challenger_id={}",
			pCha->GetValidGuildID(), dwChallID);
		//pCha->SystemNotice( "!" );
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00081) );
		return false;
	}
	else if( pCha->GetValidGuildID() == dwGuildID )
	{
		ToLogService("common", "Guild Challenge rejected: self-targeted challenge. guild_id={}", pCha->GetValidGuildID());
		//pCha->SystemNotice( "!" );
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00082) );
		return false;
	}
	else if( dwMoney < dwChallMoney + 50000 )
	{
		ToLogService("common", "Guild Challenge rejected: bid too low. guild_id={}, offered_money={}, current_bid={}",
			pCha->GetValidGuildID(), dwMoney, dwChallMoney);
		//pCha->SystemNotice( "!%u", dwMoney );
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00083), dwMoney );
		return false;
	}

	if( !pCha->HasMoney( dwMoney ) )
	{
		ToLogService("common", "Guild Challenge rejected: challenger lacks money. guild_id={}, offered_money={}",
			pCha->GetValidGuildID(), dwMoney);
		//pCha->SystemNotice( "!%u", dwMoney );
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00084), dwMoney );
		return false;
	}
	ToLogService("common", "Guild Challenge contested target resolved. challenger_guild_id={}, target_guild_id={}, previous_challenger_id={}, current_bid={}, offered_money={}, requested_level={}, own_level={}",
		pCha->GetGuildID(), dwGuildID, dwChallID, dwChallMoney, dwMoney, byLevel, byLvData);

	ScopedDbTransaction transaction(*this);
	if( !transaction.Begun() )
	{
		ToLogService("common", "Guild Challenge failed: begin_tran rejected. challenger_guild_id={}, target_guild_id={}, money={}",
			pCha->GetGuildID(), dwGuildID, dwMoney);
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00068));
		return false;
	}

	// 	
	if (_snprintf_s(sql, sizeof(sql), _TRUNCATE,
		"update guild set challid =%d,challmoney =%d where guild_id =%d \
					and challmoney < %d and challstart = 0",
		pCha->GetGuildID(), dwMoney, dwGuildID, dwMoney) < 0)
	{
		ToLogService("common", "Guild Challenge failed: target update SQL build overflow. challenger_guild_id={}, target_guild_id={}, money={}",
			pCha->GetGuildID(), dwGuildID, dwMoney);
		transaction.Rollback();
		pCha->SystemNotice(RES_STRING(GM_GAMEDB_CPP_00085));
		return false;
	}
	SQLRETURN l_sqlret =exec_sql_direct(sql);
	if( !DBOK( l_sqlret ) || get_affected_rows() != 1 )
	{
		ToLogService("common", "Guild Challenge failed: target update rejected. challenger_guild_id={}, target_guild_id={}, exec_result={}, affected_rows={}",
			pCha->GetGuildID(), dwGuildID, static_cast<int>(l_sqlret), get_affected_rows());
		transaction.Rollback();
		//pCha->SystemNotice( "!" );
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00085) );
		return false;
	}

	if( !pCha->TakeMoney( RES_STRING(GM_GAMEDB_CPP_00073), dwMoney ) )
	{
		ToLogService("common", "Guild Challenge failed: money deduction rejected before commit. challenger_guild_id={}, target_guild_id={}, money={}",
			pCha->GetGuildID(), dwGuildID, dwMoney);
		transaction.Rollback();
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00084), dwMoney );
		return false;
	}

	if( !transaction.Commit() )
	{
		ToLogService("common", "Guild Challenge failed: commit_tran rejected. challenger_guild_id={}, target_guild_id={}",
			pCha->GetGuildID(), dwGuildID);
		pCha->AddMoney( "", dwMoney );
		transaction.Rollback();
		//pCha->SystemNotice( "!" );
		pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00085) );
		return false;
	}
	ToLogService("common", "Guild Challenge commit completed. challenger_guild_id={}, target_guild_id={}, previous_challenger_id={}, money={}",
		pCha->GetGuildID(), dwGuildID, dwChallID, dwMoney);
	ToLogService("common", "Guild Challenge commit completed. challenger_guild_id={}, target_guild_id={}, previous_challenger_id={}, money={}",
		pCha->GetGuildID(), dwGuildID, dwChallID, dwMoney);

	// 
	ToLogService("common", "Guild Challenge local money deduction completed. challenger_guild_id={}, money={}",
		pCha->GetGuildID(), dwMoney);
	// 
	if( dwChallID > 0 && dwChallMoney > 0 )
	{
		//  :     (GameServerGroup)
		auto l_wpk = net::msg::serialize(net::msg::GmGuildChallMoneyMessage{(int64_t)dwChallID, (int64_t)dwChallMoney, szGuild, pCha->GetGuildName()});
		pCha->ReflectINFof(pCha,l_wpk);
		ToLogService("common", "Guild Challenge previous challenger notified. target_guild_id={}, previous_challenger_id={}, previous_bid={}",
			dwGuildID, dwChallID, dwChallMoney);
	}
	else
	{
		ToLogService("common", "Guild Challenge previous challenger notification skipped. target_guild_id={}, previous_challenger_id={}, previous_bid={}",
			dwGuildID, dwChallID, dwChallMoney);
	}

	ToLogService("common", "Guild Challenge succeeded. challenger_guild_id={}, target_guild_id={}, previous_challenger_id={}, money={}",
		pCha->GetGuildID(), dwGuildID, dwChallID, dwMoney);
	ListChallenge( pCha );
	return true;
}

void CTableGuild::ListChallenge( CCharacter* pCha )
{
	ToLogService("common", "CTableGuild::ListChallenge requested. has_character={}, guild_id={}",
		pCha ? 1 : 0, pCha ? pCha->GetValidGuildID() : 0);
	ToLogService("common", "Guild ListChallenge start. has_character={}, guild_id={}",
		pCha != nullptr, pCha != nullptr ? pCha->GetValidGuildID() : 0);
	string buf1[6];
	string buf2[6];
	char filter[80];

	DWORD dwGuildID = 0;
	DWORD dwChallID = 0;
	DWORD dwChallMoney = 0;
	DWORD dwLeaderID = 0;
	BYTE  byStart = 0;

	//  :   
	net::msg::McGuildListChallMessage challMsg{};

	const char*param	="guild_id, guild_name, challid, challmoney, leader_id, challstart";
	if( pCha->GetValidGuildID() > 0 )
	{
		if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "guild_id =%d", pCha->GetValidGuildID()) < 0)
		{
			ToLogService("common", "Guild ListChallenge failed: self guild filter build overflow. guild_id={}", pCha->GetValidGuildID());
			return;
		}
		int	 l_retrow =0;
		bool l_ret = _get_row(buf1, 6, param, filter, &l_retrow);
		if(l_retrow ==1)
		{
			try { challMsg.isLeader = (pCha->GetID() == std::stoi(buf1[4])) ? 1 : 0; } catch (...) { challMsg.isLeader = 0; }
			ToLogService("common", "Guild ListChallenge self summary resolved. guild_id={}, is_leader={}, row_count={}",
				pCha->GetValidGuildID(), challMsg.isLeader, l_retrow);
			ToLogService("common", "Guild ListChallenge self summary tuple captured. guild_id={}, leader_id={}, challenger_id={}, started={}",
				pCha->GetValidGuildID(), buf1[4].c_str(), buf1[2].c_str(), buf1[5].c_str());
		}
		else
		{
			ToLogService("common", "Guild ListChallenge failed: self guild lookup row mismatch. guild_id={}, row_count={}, get_row_result={}",
				pCha->GetValidGuildID(), l_retrow, l_ret ? 1 : 0);
			pCha->SystemNotice( RES_STRING(GM_GAMEDB_CPP_00066) );
			return;
		}
	}
	else
	{
		ToLogService("common", "Guild ListChallenge info: caller has no guild context. character_id={}", pCha != nullptr ? pCha->GetID() : 0);
	}

	for( int i = 1; i <= 3; ++i )
	{
		ToLogService("common", "Guild ListChallenge info: scanning level slot. caller_guild_id={}, level={}",
			pCha->GetValidGuildID(), i);
		if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "challlevel =%d", i) < 0)
		{
			ToLogService("common", "Guild ListChallenge failed: level filter build overflow. guild_id={}, level={}",
				pCha->GetValidGuildID(), i);
			continue;
		}
		int	 l_retrow =0;
		bool l_ret = _get_row(buf1, 6, param, filter, &l_retrow);
		if(l_retrow ==1)
		{
			try { dwGuildID = static_cast<DWORD>(std::stoi(buf1[0])); } catch (...) { dwGuildID = 0; }
			try { dwChallID = static_cast<DWORD>(std::stoi(buf1[2])); } catch (...) { dwChallID = 0; }
			try { dwChallMoney = static_cast<DWORD>(std::stoi(buf1[3])); } catch (...) { dwChallMoney = 0; }
			try { byStart = static_cast<BYTE>(std::stoi(buf1[5])); } catch (...) { byStart = 0; }
			ToLogService("common", "Guild ListChallenge level resolved. level={}, guild_id={}, challenger_id={}, money={}, started={}",
				i, dwGuildID, dwChallID, dwChallMoney, byStart);
			ToLogService("common", "Guild ListChallenge owner tuple captured. level={}, owner_name={}",
				i, buf1[1].c_str());

			if( dwChallID != 0 )
			{
				if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "guild_id =%d", dwChallID) < 0)
				{
					ToLogService("common", "Guild ListChallenge failed: challenger filter build overflow. level={}, challenger_id={}",
						i, dwChallID);
					continue;
				}
				bool l_ret2 = _get_row(buf2, 6, param, filter, &l_retrow);
				if(l_retrow ==1)
				{
					challMsg.entries[i-1] = {static_cast<int64_t>(i), static_cast<int64_t>(byStart), std::string(buf1[1].c_str()), std::string(buf2[1].c_str()), static_cast<int64_t>(dwChallMoney)};
					ToLogService("common", "Guild ListChallenge challenger resolved. level={}, owner_guild={}, challenger_guild={}, money={}",
						i, dwGuildID, dwChallID, dwChallMoney);
					ToLogService("common", "Guild ListChallenge challenger tuple captured. level={}, challenger_name={}",
						i, buf2[1].c_str());
				}
				else
				{
					ToLogService("common", "Guild ListChallenge failed: challenger lookup row mismatch. level={}, challenger_id={}, row_count={}, get_row_result={}",
						i, dwChallID, l_retrow, l_ret2 ? 1 : 0);
				}
			}
			else
			{
				challMsg.entries[i-1] = {static_cast<int64_t>(i), static_cast<int64_t>(byStart), std::string(buf1[1].c_str()), std::string(""), static_cast<int64_t>(dwChallMoney)};
				ToLogService("common", "Guild ListChallenge level has no challenger. level={}, owner_guild={}, money={}, started={}",
					i, dwGuildID, dwChallMoney, byStart);
				ToLogService("common", "Guild ListChallenge uncontested owner tuple ready. level={}, owner_name={}",
					i, buf1[1].c_str());
			}
		}
		else
		{
			ToLogService("common", "Guild ListChallenge info: no single row for level. level={}, row_count={}, get_row_result={}",
				i, l_retrow, l_ret ? 1 : 0);
		}
	}
	auto l_wpk = net::msg::serialize(challMsg);
	ToLogService("common", "Guild ListChallenge info: dispatching serialized challenge list. guild_id={}, is_leader={}",
		pCha->GetValidGuildID(), challMsg.isLeader);
	pCha->ReflectINFof(pCha,l_wpk);
	ToLogService("common", "Guild ListChallenge succeeded. guild_id={}, is_leader={}, levels_serialized=3",
		pCha->GetValidGuildID(), challMsg.isLeader);
}

bool CTableGuild::HasGuildLevel( CCharacter* pChar, BYTE byLevel )
{
	ToLogService("common", "CTableGuild::HasGuildLevel requested. has_character={}, guild_id={}, requested_level={}",
		pChar ? 1 : 0, pChar ? pChar->GetValidGuildID() : 0, static_cast<int>(byLevel));
	ToLogService("common", "Guild HasGuildLevel start. has_character={}, guild_id={}, requested_level={}",
		pChar != nullptr, pChar != nullptr ? pChar->GetValidGuildID() : 0, byLevel);

	if (!pChar)
	{
		ToLogService("common", "Guild HasGuildLevel skipped: null character. requested_level={}", byLevel);
		return false;
	}

	if( !pChar->HasGuild() )
	{
		ToLogService("common", "Guild HasGuildLevel skipped: character has no guild. character_id={}, requested_level={}",
			pChar->GetID(), byLevel);
		return false;
	}

	string buf[1];
	char filter[80];
	BYTE byData = 0;
	const char*param	="challlevel";
	if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "guild_id =%d", pChar->GetValidGuildID()) < 0)
	{
		ToLogService("common", "Guild HasGuildLevel failed: filter build overflow. guild_id={}, requested_level={}",
			pChar->GetValidGuildID(), byLevel);
		return false;
	}
	int	 l_retrow =0;
	bool l_ret = _get_row(buf, 1, param, filter, &l_retrow);
	if(l_retrow ==1)
	{
		try { byData = static_cast<BYTE>(std::stoi(buf[0])); } catch (...) { byData = 0; }
		const bool matches = byLevel == byData;
		ToLogService("common", "Guild HasGuildLevel resolved. guild_id={}, requested_level={}, current_level={}, matches={}",
			pChar->GetValidGuildID(), byLevel, byData, matches ? 1 : 0);
		if (matches)
		{
			ToLogService("common", "Guild HasGuildLevel succeeded: requested level matches current level. guild_id={}, level={}",
				pChar->GetValidGuildID(), byLevel);
		}
		else
		{
			ToLogService("common", "Guild HasGuildLevel info: requested level differs from current level. guild_id={}, requested_level={}, current_level={}",
				pChar->GetValidGuildID(), byLevel, byData);
		}
		return matches;
	}
	if (l_retrow == 0)
	{
		ToLogService("common", "Guild HasGuildLevel failed: no guild level row found. guild_id={}, requested_level={}",
			pChar->GetValidGuildID(), byLevel);
	}
	else if (l_retrow > 1)
	{
		ToLogService("common", "Guild HasGuildLevel failed: duplicate guild level rows found. guild_id={}, requested_level={}, row_count={}",
			pChar->GetValidGuildID(), byLevel, l_retrow);
	}
	ToLogService("common", "Guild HasGuildLevel failed: row mismatch. guild_id={}, requested_level={}, row_count={}, get_row_result={}",
		pChar->GetValidGuildID(), byLevel, l_retrow, l_ret ? 1 : 0);
	return false;
}

bool CTableGuild::HasCall( BYTE byLevel )
{
	ToLogService("common", "CTableGuild::HasCall requested. level={}", static_cast<int>(byLevel));
	ToLogService("common", "Guild HasCall start. level={}", byLevel);
	string buf[5];
	char filter[80];

	char  szGuild[64];
	memset( szGuild, 0, 64 );
	DWORD dwGuildID = 0;
	DWORD dwChallID = 0;
	DWORD dwChallMoney = 0;
	const char*param	="guild_id, guild_name, challid, challmoney, challstart";
	if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "challlevel =%d", byLevel) < 0)
	{
		ToLogService("common", "Guild HasCall failed: filter build overflow. level={}", byLevel);
		return false;
	}
	int	 l_retrow =0;
	BYTE byStart = 0;
	bool l_ret = _get_row(buf, 5, param, filter, &l_retrow);
	if(l_retrow ==1)
	{
		try { dwGuildID = static_cast<DWORD>(std::stoi(buf[0])); } catch (...) { dwGuildID = 0; }
		strncpy_s( szGuild, sizeof(szGuild), buf[1].c_str(), _TRUNCATE );
		try { dwChallID = static_cast<DWORD>(std::stoi(buf[2])); } catch (...) { dwChallID = 0; }
		try { dwChallMoney = static_cast<DWORD>(std::stoi(buf[3])); } catch (...) { dwChallMoney = 0; }
		try { byStart = static_cast<BYTE>(std::stoi(buf[4])); } catch (...) { byStart = 0; }
		const bool hasCall = dwChallID != 0 && byStart == 1;
		ToLogService("common", "Guild HasCall resolved. level={}, guild_id={}, challenger_id={}, money={}, started={}, has_call={}",
			byLevel, dwGuildID, dwChallID, dwChallMoney, byStart, hasCall ? 1 : 0);
		ToLogService("common", "Guild HasCall info: owner tuple resolved. level={}, guild_id={}, guild_name={}",
			byLevel, dwGuildID, szGuild);
		if (dwChallID == 0)
		{
			ToLogService("common", "Guild HasCall info: no challenger assigned. level={}, guild_id={}", byLevel, dwGuildID);
		}
		else if (byStart != 1)
		{
			ToLogService("common", "Guild HasCall info: challenger assigned but battle not started. level={}, guild_id={}, challenger_id={}, started={}",
				byLevel, dwGuildID, dwChallID, byStart);
		}
		else
		{
			ToLogService("common", "Guild HasCall succeeded: active challenge detected. level={}, guild_id={}, challenger_id={}, money={}",
				byLevel, dwGuildID, dwChallID, dwChallMoney);
		}
		return hasCall;
	}
	if (l_retrow == 0)
	{
		ToLogService("common", "Guild HasCall failed: no challenge row found. level={}", byLevel);
	}
	else if (l_retrow > 1)
	{
		ToLogService("common", "Guild HasCall failed: duplicate challenge rows found. level={}, row_count={}", byLevel, l_retrow);
	}
	ToLogService("common", "Guild HasCall failed: row mismatch. level={}, row_count={}, get_row_result={}",
		byLevel, l_retrow, l_ret ? 1 : 0);
	return false;
}

bool CTableGuild::StartChall( BYTE byLevel )
{
	ToLogService("common", "CTableGuild::StartChall requested. level={}", static_cast<int>(byLevel));
	//LG( "", "%d...\n", byLevel ); 
	ToLogService("common", "range level {} challenge start treat with....", byLevel ); 
	ToLogService("common", "Guild StartChall start. level={}", byLevel);
	string buf[4];
	char filter[80];

	char  szGuild[64];
	memset( szGuild, 0, 64 );
	DWORD dwGuildID = 0;
	DWORD dwChallID = 0;
	DWORD dwChallMoney = 0;
	const char*param	="guild_id, guild_name, challid, challmoney";
	if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "challlevel =%d", byLevel) < 0)
	{
		ToLogService("common", "Guild StartChall failed: filter build overflow. level={}", byLevel);
		return false;
	}
	int	 l_retrow =0;
	bool l_ret = _get_row(buf, 4, param, filter, &l_retrow);
	if(l_retrow ==1)
	{
		try { dwGuildID = static_cast<DWORD>(std::stoi(buf[0])); } catch (...) { dwGuildID = 0; }
		strncpy_s( szGuild, sizeof(szGuild), buf[1].c_str(), _TRUNCATE );
		try { dwChallID = static_cast<DWORD>(std::stoi(buf[2])); } catch (...) { dwChallID = 0; }
		try { dwChallMoney = static_cast<DWORD>(std::stoi(buf[3])); } catch (...) { dwChallMoney = 0; }
		ToLogService("common", "Guild StartChall challenger resolved. level={}, guild_id={}, challenger_id={}, money={}",
			byLevel, dwGuildID, dwChallID, dwChallMoney);
		ToLogService("common", "Guild StartChall info: owner tuple resolved. level={}, guild_id={}, guild_name={}",
			byLevel, dwGuildID, szGuild);
	}else
	{
		if (l_retrow == 0)
		{
			ToLogService("common", "Guild StartChall failed: no challenger row found. level={}", byLevel);
		}
		else if (l_retrow > 1)
		{
			ToLogService("common", "Guild StartChall failed: duplicate challenger rows found. level={}, row_count={}", byLevel, l_retrow);
		}
		ToLogService("common", "Guild StartChall failed: challenger lookup row mismatch. level={}, row_count={}, get_row_result={}",
			byLevel, l_retrow, l_ret ? 1 : 0);
		return false;
	}

	if( dwGuildID == 0 )
	{
		ToLogService("common", "Guild StartChall failed: resolved guild id is zero. level={}", byLevel);
		return false;
	}
	if (dwChallID == 0)
	{
		ToLogService("common", "Guild StartChall info: owner has no challenger guild bound at activation time. level={}, guild_id={}",
			byLevel, dwGuildID);
	}

	//
	char sql[SQL_MAXLEN];
	ToLogService("common", "Guild StartChall info: preparing activation update. level={}, guild_id={}, challenger_id={}",
		byLevel, dwGuildID, dwChallID);
	if (_snprintf_s(sql, sizeof(sql), _TRUNCATE, "update guild set challstart = 1 where guild_id =%d and challstart = 0",
		dwGuildID) < 0)
	{
		ToLogService("common", "Guild StartChall failed: start SQL build overflow. guild_id={}, level={}", dwGuildID, byLevel);
		return false;
	}
	SQLRETURN l_sqlret =exec_sql_direct(sql);
	if( !DBOK( l_sqlret ) || get_affected_rows() != 1 )
	{
		//LG( "", "!!" );
		ToLogService("common", "Guild StartChall failed: start update rejected. guild_id={}, level={}, exec_result={}, affected_rows={}",
			dwGuildID, byLevel, static_cast<int>(l_sqlret), get_affected_rows());
		ToLogService("common", "challenge consortia data operator failed!consortia battle already start or inexistence!" );
		return false;
	}

	//LG( "", "%d!GUILD1 = %d, GUILD2 = %d, Money = %u.\n", byLevel, dwGuildID, dwChallID, dwChallMoney );
	ToLogService("common", "range level {} challenge start succeed !GUILD1 = {}, GUILD2 = {}, Money = {}.", byLevel, dwGuildID, dwChallID, dwChallMoney );
	ToLogService("common", "Guild StartChall info: activation update committed. level={}, guild_id={}, challenger_id={}, money={}",
		byLevel, dwGuildID, dwChallID, dwChallMoney);
	ToLogService("common", "Guild StartChall succeeded. level={}, guild_id={}, challenger_id={}, money={}",
		byLevel, dwGuildID, dwChallID, dwChallMoney);
	return true;
}

void CTableGuild::EndChall( DWORD dwGuild1, DWORD dwGuild2, BOOL bChall )
{
	ToLogService("common", "CTableGuild::EndChall requested. guild1_id={}, guild2_id={}, attacker_won={}",
		dwGuild1, dwGuild2, bChall ? 1 : 0);
	//LG( "", "GUILD1 = %d, GUILD2 = %d...\n", dwGuild1, dwGuild2 ); 
	ToLogService("common", "arranger level consortia game start operator finish GUILD1 = {}, GUILD2 = {}...", dwGuild1, dwGuild2 ); 
	ToLogService("common", "Guild EndChall start. guild1_id={}, guild2_id={}, attacker_won={}",
		dwGuild1, dwGuild2, bChall ? 1 : 0);
	string buf[5];
	char filter[80];

	char  szGuild[64];
	memset( szGuild, 0, 64 );
	DWORD dwGuildID = 0;
	DWORD dwChallID = 0;
	DWORD dwChallMoney = 0;
	BYTE  byLevel = 0;
	BYTE  byStart = 0;
	const char*param	="challstart, guild_name, challid, challmoney, challlevel";
	ToLogService("common", "Guild EndChall info: preparing first guild lookup. guild1_id={}, guild2_id={}",
		dwGuild1, dwGuild2);
	if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "guild_id =%d", dwGuild1) < 0)
	{
		ToLogService("common", "Guild EndChall failed: first guild filter build overflow. guild1_id={}, guild2_id={}",
			dwGuild1, dwGuild2);
		return;
	}
	int	 l_retrow =0;
	bool l_ret = _get_row(buf, 5, param, filter, &l_retrow);
	if(l_retrow ==1)
	{
		try { byStart = static_cast<BYTE>(std::stoi(buf[0])); } catch (...) { byStart = 0; }
		strncpy_s( szGuild, sizeof(szGuild), buf[1].c_str(), _TRUNCATE );
		try { dwChallID = static_cast<DWORD>(std::stoi(buf[2])); } catch (...) { dwChallID = 0; }
		try { dwChallMoney = static_cast<DWORD>(std::stoi(buf[3])); } catch (...) { dwChallMoney = 0; }
		try { byLevel = static_cast<BYTE>(std::stoi(buf[4])); } catch (...) { byLevel = 0; }
		ToLogService("common", "Guild EndChall first guild lookup resolved. guild_id={}, challenger_id={}, money={}, level={}, start={}",
			dwGuild1, dwChallID, dwChallMoney, byLevel, byStart);
		ToLogService("common", "Guild EndChall first guild tuple resolved. guild_id={}, guild_name={}",
			dwGuild1, szGuild);
		if( dwChallID == dwGuild2 )
		{
			ToLogService("common", "Guild EndChall routing through first guild match. guild1_id={}, guild2_id={}, chall_flag={}",
				dwGuild1, dwGuild2, bChall ? 1 : 0);
			ToLogService("common", "Guild EndChall info: dispatching ChallMoney from first guild route. level={}, money={}",
				byLevel, dwChallMoney);
			ChallMoney( byLevel, bChall, dwGuild1, dwGuild2, dwChallMoney );
			//LG( "", "%d!GUILD1 = %d, GUILD2 = %d, Money = %u.\n", byLevel, dwGuild1, dwGuild2, dwChallMoney );
			ToLogService("common", "range level {} consortia challenge over!GUILD1 = {}, GUILD2 = {}, Money = {}.", byLevel, dwGuild1, dwGuild2, dwChallMoney );	
			return;
		}
		ToLogService("common", "Guild EndChall info: first guild challenger mismatch. guild1_id={}, expected_challenger_id={}, actual_challenger_id={}, started={}",
			dwGuild1, dwGuild2, dwChallID, byStart);
	}
	else
	{
		ToLogService("common", "Guild EndChall first guild lookup row mismatch. guild_id={}, row_count={}", dwGuild1, l_retrow);
	}

	ToLogService("common", "Guild EndChall info: preparing second guild lookup. guild1_id={}, guild2_id={}",
		dwGuild1, dwGuild2);
	if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "guild_id =%d", dwGuild2) < 0)
	{
		ToLogService("common", "Guild EndChall failed: second guild filter build overflow. guild1_id={}, guild2_id={}",
			dwGuild1, dwGuild2);
		return;
	}
	l_ret = _get_row(buf, 5, param, filter, &l_retrow);
	if(l_retrow ==1)
	{
		try { byStart = static_cast<BYTE>(std::stoi(buf[0])); } catch (...) { byStart = 0; }
		strncpy_s( szGuild, sizeof(szGuild), buf[1].c_str(), _TRUNCATE );
		try { dwChallID = static_cast<DWORD>(std::stoi(buf[2])); } catch (...) { dwChallID = 0; }
		try { dwChallMoney = static_cast<DWORD>(std::stoi(buf[3])); } catch (...) { dwChallMoney = 0; }
		try { byLevel = static_cast<BYTE>(std::stoi(buf[4])); } catch (...) { byLevel = 0; }
		ToLogService("common", "Guild EndChall second guild lookup resolved. guild_id={}, challenger_id={}, money={}, level={}, start={}",
			dwGuild2, dwChallID, dwChallMoney, byLevel, byStart);
		ToLogService("common", "Guild EndChall second guild tuple resolved. guild_id={}, guild_name={}",
			dwGuild2, szGuild);
		if( dwChallID == dwGuild1 )
		{
			ToLogService("common", "Guild EndChall routing through second guild match. guild1_id={}, guild2_id={}, chall_flag={}",
				dwGuild1, dwGuild2, bChall ? 1 : 0);
			ToLogService("common", "Guild EndChall info: dispatching ChallMoney from second guild route. level={}, money={}",
				byLevel, dwChallMoney);
			ChallMoney( byLevel, !bChall, dwGuild2, dwGuild1, dwChallMoney );
			//LG( "", "%d!GUILD1 = %d, GUILD2 = %d, Money = %u.\n", byLevel, dwGuild2, dwGuild1, dwChallMoney );
			ToLogService("common", "range level {} consortia challenge over!GUILD1 = {}, GUILD2 = {}, Money = {}.", byLevel, dwGuild2, dwGuild1, dwChallMoney );
			return;
		}
		ToLogService("common", "Guild EndChall info: second guild challenger mismatch. guild2_id={}, expected_challenger_id={}, actual_challenger_id={}, started={}",
			dwGuild2, dwGuild1, dwChallID, byStart);
	}
	else
	{
		ToLogService("common", "Guild EndChall second guild lookup row mismatch. guild_id={}, row_count={}", dwGuild2, l_retrow);
	}

	//LG( "", "!GUILD1 = %d, GUILD2 = %d, ChallFlag = %d.\n", dwGuild1, dwGuild2, ( bChall ) ? 1 : 0 ); 
	ToLogService("common", "Guild EndChall failed: no matching challenger relation found after both lookups. guild1_id={}, guild2_id={}, attacker_won={}",
		dwGuild1, dwGuild2, bChall ? 1 : 0);
	ToLogService("common", "consortia challenge result disposal failed!GUILD1 = {}, GUILD2 = {}, ChallFlag = {}.", dwGuild1, dwGuild2, ( bChall ) ? 1 : 0 ); 
}

bool CTableGuild::ChallWin( BOOL bUpdate, BYTE byLevel, DWORD dwWinGuildID, DWORD dwFailerGuildID )
{
	ToLogService("common", "CTableGuild::ChallWin requested. update_loser={}, level={}, winner_guild_id={}, loser_guild_id={}",
		bUpdate ? 1 : 0, static_cast<int>(byLevel), dwWinGuildID, dwFailerGuildID);
	// 
	ToLogService("common", "Guild ChallWin start. update_loser={}, level={}, winner_guild_id={}, loser_guild_id={}",
		bUpdate ? 1 : 0, byLevel, dwWinGuildID, dwFailerGuildID);
	if( !begin_tran() )
	{
		//LG( "", "!" );
		ToLogService("common", "Guild ChallWin failed: begin_tran rejected. update_loser={}, level={}, winner_guild_id={}, loser_guild_id={}",
			bUpdate ? 1 : 0, byLevel, dwWinGuildID, dwFailerGuildID);
		ToLogService("common", "challenge consortia finish,update consortia data start affair failed!" );
		return false;
	}

	//
	char sql[SQL_MAXLEN];
	SQLRETURN l_sqlret;
	if( !bUpdate )
	{
		// No DB update needed for the losing guild (already at level 0).
		// Transaction will still commit the winner update below.
		ToLogService("common", "Guild ChallWin info: loser update skipped because winner path only. level={}, winner_guild_id={}, loser_guild_id={}",
			byLevel, dwWinGuildID, dwFailerGuildID);
		ToLogService("common", "Guild ChallWin info: proceeding directly to winner update. winner_guild_id={}, final_level={}",
			dwWinGuildID, byLevel);
	}
	else
	{
		ToLogService("common", "Guild ChallWin info: loser update path enabled. winner_guild_id={}, loser_guild_id={}, requested_level={}",
			dwWinGuildID, dwFailerGuildID, byLevel);
		string buf[5];
		char filter[80];

		BYTE  byLvData = 0;
		const char*param	="challlevel";
		if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "guild_id =%d", dwWinGuildID) < 0)
		{
			ToLogService("common", "Guild ChallWin failed: winner level filter build overflow. winner_guild_id={}", dwWinGuildID);
			this->rollback();
			return false;
		}
		int	 l_retrow =0;
		bool l_ret = _get_row(buf, 5, param, filter, &l_retrow);
		if(l_retrow ==1)
		{
			try { byLvData = static_cast<BYTE>(std::stoi(buf[0])); } catch (...) { byLvData = 0; }
			ToLogService("common", "Guild ChallWin winner level resolved. winner_guild_id={}, current_level={}, requested_level={}",
				dwWinGuildID, byLvData, byLevel);
		}
		else
		{
			//LG( "", "!GUILDID = %d, WINID = %d.\n", dwFailerGuildID, dwWinGuildID );
			ToLogService("common", "Guild ChallWin failed: winner level lookup row mismatch. winner_guild_id={}, loser_guild_id={}, row_count={}",
				dwWinGuildID, dwFailerGuildID, l_retrow);
			ToLogService("common", "finish challenge consortialeizhu failed:inquire about failed consortia level info failed!GUILDID = {}, WINID = {}.", dwFailerGuildID, dwWinGuildID );
			this->rollback();
			return false;
		}

		if( byLvData > 0 )
		{
			// 
			if( byLvData < byLevel )
			{
				ToLogService("common", "Guild ChallWin info: preserving winner target level and using previous winner level for loser downgrade. winner_guild_id={}, loser_guild_id={}, winner_level={}, target_level={}",
					dwWinGuildID, dwFailerGuildID, byLvData, byLevel);
			}
			ToLogService("common", "Guild ChallWin info: loser downgrade path selected. loser_guild_id={}, downgraded_level={}",
				dwFailerGuildID, byLvData);

			if (_snprintf_s(sql, sizeof(sql), _TRUNCATE,
				"update guild set challid = 0, challstart = 0, challmoney = 0, challlevel = %d where guild_id =%d",
				byLvData, dwFailerGuildID) < 0)
			{
				ToLogService("common", "Guild ChallWin failed: loser downgrade SQL build overflow. loser_guild_id={}, downgraded_level={}",
					dwFailerGuildID, byLvData);
				this->rollback();
				return false;
			}
			l_sqlret =exec_sql_direct(sql);
			if( !DBOK( l_sqlret ) || get_affected_rows() != 1 )
			{
				ToLogService("common", "Guild ChallWin failed: loser downgrade update rejected. loser_guild_id={}, exec_result={}, affected_rows={}",
					dwFailerGuildID, static_cast<int>(l_sqlret), get_affected_rows());
				this->rollback();
				//LG( "", "!!ID = %d.%d.\n", dwFailerGuildID, byLevel );
				ToLogService("common", "challenge consortia over,leizhu failed:update lost consortia data operater failed! consortiaID = {}.consortia level:{}.",dwFailerGuildID, byLevel );
				return false;
			}
			ToLogService("common", "Guild ChallWin info: loser downgrade applied. loser_guild_id={}, downgraded_level={}, exec_result={}, affected_rows={}",
				dwFailerGuildID, byLvData, static_cast<int>(l_sqlret), get_affected_rows());
		}
		else
		{
			ToLogService("common", "Guild ChallWin info: loser reset-to-zero path selected. loser_guild_id={}",
				dwFailerGuildID);
			if (_snprintf_s(sql, sizeof(sql), _TRUNCATE,
				"update guild set challid = 0, challstart = 0, challmoney = 0, challlevel = 0 where guild_id =%d",
				dwFailerGuildID) < 0)
			{
				ToLogService("common", "Guild ChallWin failed: loser reset SQL build overflow. loser_guild_id={}", dwFailerGuildID);
				this->rollback();
				return false;
			}
			l_sqlret =exec_sql_direct(sql);
			if( !DBOK( l_sqlret ) || get_affected_rows() != 1 )
			{
				ToLogService("common", "Guild ChallWin failed: loser reset update rejected. loser_guild_id={}, exec_result={}, affected_rows={}",
					dwFailerGuildID, static_cast<int>(l_sqlret), get_affected_rows());
				this->rollback();
				//LG( "", "!!ID = %d.%d.\n", dwFailerGuildID, byLevel );
				ToLogService("common", "challenge consortia over,leizhu failed:update lost consortia data operater failed! consortiaID = {}.consortia level:{}.",dwFailerGuildID, byLevel );
				return false;
			}
			ToLogService("common", "Guild ChallWin info: loser reset applied. loser_guild_id={}, exec_result={}, affected_rows={}",
				dwFailerGuildID, static_cast<int>(l_sqlret), get_affected_rows());
		}
	}

	ToLogService("common", "Guild ChallWin info: preparing winner update. winner_guild_id={}, final_level={}",
		dwWinGuildID, byLevel);
	if (_snprintf_s(sql, sizeof(sql), _TRUNCATE,
		"update guild set challid = 0, challstart = 0, challmoney = 0, challlevel = %d where guild_id =%d",
		byLevel, dwWinGuildID) < 0)
	{
		ToLogService("common", "Guild ChallWin failed: winner update SQL build overflow. winner_guild_id={}, level={}",
			dwWinGuildID, byLevel);
		this->rollback();
		return false;
	}
	l_sqlret =exec_sql_direct(sql);
	if( !DBOK( l_sqlret ) || get_affected_rows() != 1 )
	{
		ToLogService("common", "Guild ChallWin failed: winner update rejected. winner_guild_id={}, exec_result={}, affected_rows={}",
			dwWinGuildID, static_cast<int>(l_sqlret), get_affected_rows());
		this->rollback();
		//LG( "", "!!ID = %d.%d.\n", dwWinGuildID, byLevel );
		ToLogService("common", "challenge consortia over,update winner consortia data operator failed!inexistence consortia!consortiaID = {}.consortia level{}.", dwWinGuildID, byLevel );
		return false;
	}
	ToLogService("common", "Guild ChallWin info: winner update applied. winner_guild_id={}, final_level={}, exec_result={}, affected_rows={}",
		dwWinGuildID, byLevel, static_cast<int>(l_sqlret), get_affected_rows());

	ToLogService("common", "Guild ChallWin info: preparing transaction commit. winner_guild_id={}, loser_guild_id={}, final_level={}",
		dwWinGuildID, dwFailerGuildID, byLevel);
	if( !commit_tran() )
	{
		ToLogService("common", "Guild ChallWin failed: commit_tran rejected. winner_guild_id={}, loser_guild_id={}",
			dwWinGuildID, dwFailerGuildID);
		this->rollback();
		//LG( "", "!.\n" );
		ToLogService("common", "challenge consortia data referring failed,retry later on" );
		return false;
	}
	ToLogService("common", "Guild ChallWin info: transaction committed. winner_guild_id={}, loser_guild_id={}, final_level={}",
		dwWinGuildID, dwFailerGuildID, byLevel);
	ToLogService("common", "Guild ChallWin info: settlement complete after commit. winner_guild_id={}, loser_guild_id={}",
		dwWinGuildID, dwFailerGuildID);
	ToLogService("common", "Guild ChallWin succeeded. update_loser={}, level={}, winner_guild_id={}, loser_guild_id={}",
		bUpdate ? 1 : 0, byLevel, dwWinGuildID, dwFailerGuildID);
	return true;
}

void CTableGuild::ChallMoney( BYTE byLevel, BOOL bChall, DWORD dwGuildID, DWORD dwChallID, DWORD dwMoney )
{
	ToLogService("common", "CTableGuild::ChallMoney requested. level={}, attacker_won={}, guild_id={}, challenger_id={}, money={}",
		static_cast<int>(byLevel), bChall ? 1 : 0, dwGuildID, dwChallID, dwMoney);
	ToLogService("common", "Guild ChallMoney start. level={}, attacker_won={}, guild_id={}, challenger_id={}, money={}",
		byLevel, bChall ? 1 : 0, dwGuildID, dwChallID, dwMoney);
	ToLogService("common", "Guild ChallMoney info: evaluating payout ratio. level={}, source_money={}", byLevel, dwMoney);
	ToLogService("common", "Guild ChallMoney info: payout target uses 80 percent ratio when prize dispatch occurs. level={}", byLevel);
	const auto CalcChallengePrizeMoney = [](DWORD money) -> DWORD
	{
		return static_cast<DWORD>((static_cast<unsigned long long>(money) * 80ULL) / 100ULL);
	};
	if( bChall )
	{
		ToLogService("common", "Guild ChallMoney info: entering attacker-win branch. winner_guild_id={}, loser_guild_id={}, level={}",
			dwGuildID, dwChallID, byLevel);
		//LG( "", "ID = %d, ID = %d, %u, %d.\n", dwGuildID, dwChallID, dwMoney, byLevel  );
		ToLogService("common", "challenge failed: winner:ID = {},loser:ID = {}, money = {},level:{}.", dwGuildID, dwChallID, dwMoney, byLevel  );
		if( !ChallWin( FALSE, byLevel, dwGuildID, dwChallID ) )
		{
			ToLogService("common", "Guild ChallMoney aborted: attacker-win settlement rejected. winner_guild_id={}, loser_guild_id={}, level={}",
				dwGuildID, dwChallID, byLevel);
			return;
		}

		if( dwChallID != 0 )
		{
			const DWORD dwOriginalMoney = dwMoney;
			dwMoney = CalcChallengePrizeMoney(dwMoney);
			ToLogService("common", "Guild ChallMoney prize computed for attacker win. winner_guild_id={}, original_money={}, prize_money={}",
				dwGuildID, dwOriginalMoney, dwMoney);
			//  :    (GameServerGroup)
			auto l_wpk = net::msg::serialize(net::msg::MpGuildChallPrizeMoneyMessage{(int64_t)dwGuildID, (int64_t)dwMoney});
			SENDTOGROUP(l_wpk);
			ToLogService("common", "Guild ChallMoney info: attacker-win group notification sent. winner_guild_id={}, prize_money={}",
				dwGuildID, dwMoney);
			ToLogService("common", "Guild ChallMoney prize dispatched for attacker win. winner_guild_id={}, prize_money={}",
				dwGuildID, dwMoney);
		}
		else
		{
			ToLogService("common", "Guild ChallMoney skipped prize dispatch: attacker win without challenger guild. winner_guild_id={}",
				dwGuildID);
		}
		ToLogService("common", "Guild ChallMoney info: attacker-win payout ratio applied. winner_guild_id={}, payout_money={}",
			dwGuildID, dwMoney);
		ToLogService("common", "Guild ChallMoney info: attacker-win branch complete before final success log. winner_guild_id={}, loser_guild_id={}, final_money={}",
			dwGuildID, dwChallID, dwMoney);
		ToLogService("common", "Guild ChallMoney succeeded for attacker win. winner_guild_id={}, loser_guild_id={}, level={}",
			dwGuildID, dwChallID, byLevel);
	}
	else
	{
		ToLogService("common", "Guild ChallMoney info: entering defender-win branch. winner_guild_id={}, loser_guild_id={}, level={}",
			dwChallID, dwGuildID, byLevel);
		//LG( "", "ID = %d, ID = %d, %u, %d.\n", dwChallID, dwGuildID, dwMoney, byLevel  );
		ToLogService("common", "challenge succeedwinner:ID = {},loser:ID = {}, money = {},level:{}.", dwChallID, dwGuildID, dwMoney, byLevel  );
		if( !ChallWin( TRUE, byLevel, dwChallID, dwGuildID ) )
		{
			ToLogService("common", "Guild ChallMoney aborted: defender-win settlement rejected. winner_guild_id={}, loser_guild_id={}, level={}",
				dwChallID, dwGuildID, byLevel);
			return;
		}

		const DWORD dwOriginalMoney = dwMoney;
		dwMoney = CalcChallengePrizeMoney(dwMoney);
		ToLogService("common", "Guild ChallMoney prize computed for defender win. winner_guild_id={}, original_money={}, prize_money={}",
			dwChallID, dwOriginalMoney, dwMoney);
		//  :    (GameServerGroup)
		auto l_wpk = net::msg::serialize(net::msg::MpGuildChallPrizeMoneyMessage{(int64_t)dwChallID, (int64_t)dwMoney});
		SENDTOGROUP(l_wpk);
		ToLogService("common", "Guild ChallMoney info: defender-win group notification sent. winner_guild_id={}, prize_money={}",
			dwChallID, dwMoney);
		ToLogService("common", "Guild ChallMoney prize dispatched for defender win. winner_guild_id={}, prize_money={}",
			dwChallID, dwMoney);
		ToLogService("common", "Guild ChallMoney info: defender-win payout ratio applied. winner_guild_id={}, payout_money={}",
			dwChallID, dwMoney);
		ToLogService("common", "Guild ChallMoney info: defender-win branch complete before final success log. winner_guild_id={}, loser_guild_id={}, final_money={}",
			dwChallID, dwGuildID, dwMoney);
		ToLogService("common", "Guild ChallMoney info: defender-win settlement ready to finalize. winner_guild_id={}, loser_guild_id={}",
			dwChallID, dwGuildID);
		ToLogService("common", "Guild ChallMoney succeeded for defender win. winner_guild_id={}, loser_guild_id={}, level={}",
			dwChallID, dwGuildID, byLevel);
	}
}

bool CTableGuild::GetChallInfo( BYTE byLevel, DWORD& dwGuildID1, DWORD& dwGuildID2, DWORD& dwMoney )
{
	ToLogService("common", "CTableGuild::GetChallInfo requested. level={}", static_cast<int>(byLevel));
	ToLogService("common", "Guild GetChallInfo start. level={}", byLevel);
	string buf[3];
	char filter[80];

	DWORD dwGuildID = 0;
	DWORD dwChallID = 0;
	DWORD dwChallMoney = 0;
	const char*param	="guild_id, challid, challmoney";
	if (_snprintf_s(filter, sizeof(filter), _TRUNCATE, "challlevel =%d", byLevel) < 0)
	{
		ToLogService("common", "Guild GetChallInfo failed: filter build overflow. level={}", byLevel);
		return false;
	}
	int	 l_retrow =0;
	bool l_ret = _get_row(buf, 3, param, filter, &l_retrow);
	ToLogService("common", "Guild GetChallInfo query completed. level={}, row_count={}, get_row_result={}",
		byLevel, l_retrow, l_ret ? 1 : 0);
	if( l_retrow == 1 )
	{
		ToLogService("common", "Guild GetChallInfo raw tuple captured. level={}, raw_guild_id={}, raw_challenger_id={}, raw_money={}",
			byLevel, buf[0].c_str(), buf[1].c_str(), buf[2].c_str());
		int parsedGuildID = 0;
		int parsedChallID = 0;
		int parsedMoney = 0;
		if (!TryParseSqlIntLiteral(buf[0].c_str(), parsedGuildID) || parsedGuildID <= 0 ||
			!TryParseSqlIntLiteral(buf[1].c_str(), parsedChallID) || parsedChallID < 0 ||
			!TryParseSqlIntLiteral(buf[2].c_str(), parsedMoney) || parsedMoney < 0)
		{
			ToLogService("common", "Guild GetChallInfo failed: invalid tuple. level={}, raw_guild_id={}, raw_challenger_id={}, raw_money={}",
				byLevel, buf[0], buf[1], buf[2]);
			return false;
		}
		dwGuildID1 = static_cast<DWORD>(parsedGuildID);
		dwGuildID2 = static_cast<DWORD>(parsedChallID);
		dwMoney = static_cast<DWORD>(parsedMoney);
		ToLogService("common", "Guild GetChallInfo parsed tuple. level={}, guild_id={}, challenger_id={}, money={}",
			byLevel, dwGuildID1, dwGuildID2, dwMoney);
		ToLogService("common", "Guild GetChallInfo succeeded. level={}, guild_id={}, challenger_id={}, money={}",
			byLevel, dwGuildID1, dwGuildID2, dwMoney);

		return true;
	}
	ToLogService("common", "Guild GetChallInfo failed: row mismatch. level={}, row_count={}, get_row_result={}",
		byLevel, l_retrow, l_ret ? 1 : 0);
	return false;
}

bool CTableCha::SetGuildPermission(int atorID, unsigned long permission, int guild_id)
{
	CDbScratchScope dbScratchScope;
	ToLogService("common", "CTableCha::SetGuildPermission requested. ator_id={}, guild_id={}, permission={}",
		atorID, guild_id, permission);
	ToLogService("common", "SetGuildPermission start. ator_id={}, guild_id={}, permission={}",
		atorID, guild_id, permission);
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE, "update %s set guild_permission=%llu where atorID=%d and guild_id = %d",
																_get_table(), static_cast<unsigned long long>(permission), atorID,guild_id) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("common", "SetGuildPermission failed: SQL build overflow. ator_id={}, guild_id={}, permission={}",
			atorID, guild_id, permission);
		return false;
	}

	if (strlen(g_sql) >= SQL_MAXLEN)
	{
		ToLogService("common", "SetGuildPermission failed: SQL length exceeded. ator_id={}, guild_id={}, sql_length={}",
			atorID, guild_id, strlen(g_sql));
		return false;
	}
	ToLogService("common", "SetGuildPermission SQL prepared. ator_id={}, guild_id={}, sql_length={}",
		atorID, guild_id, strlen(g_sql));

	short sExec = exec_sql_direct(g_sql);
	ToLogService("common", "SetGuildPermission exec completed. ator_id={}, guild_id={}, exec_result={}",
		atorID, guild_id, static_cast<int>(sExec));
	if (!DBOK(sExec))
	{
		ToLogService("common", "SetGuildPermission failed: execute rejected. ator_id={}, guild_id={}, exec_result={}",
			atorID, guild_id, static_cast<int>(sExec));
		return false;
	}

	if (DBNODATA(sExec))
	{
		ToLogService("common", "SetGuildPermission failed: DBNODATA. ator_id={}, guild_id={}", atorID, guild_id);
		return false;
	}

	if (get_affected_rows() != 1)
	{
		ToLogService("common", "SetGuildPermission failed: affected rows mismatch. ator_id={}, guild_id={}, affected_rows={}",
			atorID, guild_id, get_affected_rows());
		return false;
	}
	ToLogService("common", "SetGuildPermission affected rows verified. ator_id={}, guild_id={}, affected_rows={}",
		atorID, guild_id, get_affected_rows());

	ToLogService("common", "SetGuildPermission succeeded. ator_id={}, guild_id={}, permission={}",
		atorID, guild_id, permission);
	return true;
}

bool CTableCha::SetChaAddr(DWORD atorID, Long addr)
{
	CDbScratchScope dbScratchScope;
	ToLogService("common", "CTableCha::SetChaAddr requested. ator_id={}, addr={}", atorID, addr);
	ToLogService("common", "SetChaAddr start. ator_id={}, addr={}", atorID, addr);
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE, "update %s set \
		endeMem=%llu\
		where atorID=%d", \
		_get_table(), static_cast<unsigned long long>(addr), atorID) < 0)
	{
		g_sql[0] = '\0';
		ToLogService("common", "SetChaAddr failed: SQL build overflow. ator_id={}, addr={}", atorID, addr);
		return false;
	}

	if (strlen(g_sql) >= SQL_MAXLEN)
	{
		ToLogService("common", "SetChaAddr failed: SQL length exceeded. ator_id={}, sql_length={}", atorID, strlen(g_sql));
		return false;
	}
	ToLogService("common", "SetChaAddr SQL prepared. ator_id={}, sql_length={}", atorID, strlen(g_sql));

	short sExec =  exec_sql_direct(g_sql);
	ToLogService("common", "SetChaAddr exec completed. ator_id={}, exec_result={}", atorID, static_cast<int>(sExec));
	if (!DBOK(sExec))
	{
		ToLogService("common", "SetChaAddr failed: execute rejected. ator_id={}, exec_result={}", atorID, static_cast<int>(sExec));
		return false;
	}

	if (DBNODATA(sExec))
	{
		ToLogService("common", "SetChaAddr failed: DBNODATA. ator_id={}", atorID);
		return false;
	}

	if (get_affected_rows() != 1)
	{
		ToLogService("common", "SetChaAddr failed: affected rows mismatch. ator_id={}, affected_rows={}", atorID, get_affected_rows());
		return false;
	}
	ToLogService("common", "SetChaAddr affected rows verified. ator_id={}, affected_rows={}", atorID, get_affected_rows());

	ToLogService("common", "SetChaAddr succeeded. ator_id={}, addr={}", atorID, addr);
	return true;
}

//===============CTableGuild End===========================================
//	2008-7-28	yyy	add	function	begin!


bool	CTableItem::LockItem(	SItemGrid*	sig,	int	iChaId	)
{
	CDbScratchScope dbScratchScope;
	ToLogService("common", "CTableItem::LockItem requested. has_item={}, current_db_id={}, character_id={}",
		sig ? 1 : 0, sig ? sig->dwDBID : 0, iChaId);
	ToLogService("common", "LockItem start. has_item={}, current_db_id={}, character_id={}",
		sig != nullptr, sig != nullptr ? sig->dwDBID : 0, iChaId);
	if (!sig)
	{
		ToLogService("common", "LockItem skipped: null item grid. character_id={}", iChaId);
		return false;
	}
	if (sig->dwDBID)
	{
		ToLogService("common", "LockItem skipped: item already has db id. character_id={}, existing_db_id={}",
			iChaId, sig->dwDBID);
		return false;
	}
	if (!begin_tran())
	{
		ToLogService("common", "LockItem failed: begin_tran rejected. character_id={}", iChaId);
		return false;
	}
	char param[] = "TOP 1 id";

	char filter[] = "WITH (UPDLOCK, HOLDLOCK) ORDER BY id DESC";

	std::string buf[1];

	int			r1 = 0;
	int			r = _get_rowOderby(buf, 1, param, filter, &r1);
	ToLogService("common", "LockItem top-id query completed. character_id={}, query_result={}, row_count={}",
		iChaId, r, r1);
	DWORD		dwDropertyID = 0;

	if (DBOK(r) && r1 > 0)
	{
		int lastPropertyID = 0;
		if (!TryParseSqlIntLiteral(buf[0].c_str(), lastPropertyID) || lastPropertyID < 0 || lastPropertyID >= INT_MAX)
		{
			ToLogService("common", "LockItem failed: invalid last property id. character_id={}, raw_last_id={}", iChaId, buf[0]);
			rollback();
			return false;
		}
		dwDropertyID = static_cast<DWORD>(lastPropertyID + 1);
		ToLogService("common", "LockItem next property id resolved from existing rows. character_id={}, next_property_id={}, raw_last_id={}",
			iChaId, dwDropertyID, buf[0].c_str());
	}
	else
	{
		dwDropertyID = 1;
		ToLogService("common", "LockItem using default property id. character_id={}, query_result={}, row_count={}",
			iChaId, r, r1);
	}
	sig->dwDBID	=	dwDropertyID;
	ToLogService("common", "LockItem assigned db id to item. character_id={}, assigned_db_id={}",
		iChaId, sig->dwDBID);
	string	s;
	long	lnCheckSum	=	0;
	if(	!SItemGrid2String(	s,	lnCheckSum,	sig,	0	)	)
	{
		ToLogService("common", "LockItem failed: item serialization rejected. character_id={}, assigned_db_id={}",
			iChaId, sig->dwDBID);
		sig->dwDBID = 0;
		rollback();
		return false;
	}
	ToLogService("common", "LockItem serialized item context. character_id={}, assigned_db_id={}, context_length={}, checksum={}",
		iChaId, sig->dwDBID, s.size(), lnCheckSum);
	if (_snprintf_s(g_sql, sizeof(g_sql), _TRUNCATE,
		"insert into property (	id,	atorID,	context,	sum,	time	) values (	?,	?,	?,	?,	getdate())") < 0)
	{
		g_sql[0] = '\0';
		ToLogService("common", "LockItem failed: SQL build overflow. character_id={}, assigned_db_id={}, context_length={}",
			iChaId, dwDropertyID, s.size());
		sig->dwDBID = 0;
		rollback();
		return false;
	}
	ToLogService("common", "LockItem SQL prepared. character_id={}, assigned_db_id={}, sql_length={}",
		iChaId, dwDropertyID, strlen(g_sql));

	std::lock_guard<std::recursive_mutex> dbLock(_db->connection_mutex());
	ScopedSqlStatement stmt(_hdbc);
	SQLHSTMT hstmt = stmt.get();
	SQLRETURN l_sqlret = stmt.AllocResult();
	if (!SQL_SUCCEEDED(l_sqlret))
	{
		handle_err(_hdbc, SQL_HANDLE_DBC, l_sqlret);
		ToLogService("common", "LockItem failed: statement allocation rejected. character_id={}, assigned_db_id={}, exec_result={}",
			iChaId, dwDropertyID, static_cast<int>(l_sqlret));
		sig->dwDBID = 0;
		rollback();
		return false;
	}

	bool insertOk = false;
	SQLLEN affectedRows = 0;
	SQLINTEGER propertyIDParam = static_cast<SQLINTEGER>(dwDropertyID);
	SQLINTEGER characterIDParam = static_cast<SQLINTEGER>(iChaId);
	SQLINTEGER checksumParam = static_cast<SQLINTEGER>(lnCheckSum);
	SQLLEN propertyIDInd = 0;
	SQLLEN characterIDInd = 0;
	SQLLEN contextLen = static_cast<SQLLEN>(s.size());
	SQLLEN checksumInd = 0;
	do
	{
		l_sqlret = stmt.SetQueryTimeout();
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, g_sql);
			break;
		}

		l_sqlret = SQLPrepare(hstmt, reinterpret_cast<SQLCHAR*>(g_sql), SQL_NTS);
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, g_sql);
			break;
		}

		l_sqlret = SQLBindParameter(hstmt, 1, SQL_PARAM_INPUT, SQL_C_SLONG, SQL_INTEGER,
			0, 0, &propertyIDParam, 0, &propertyIDInd);
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, g_sql);
			break;
		}

		l_sqlret = SQLBindParameter(hstmt, 2, SQL_PARAM_INPUT, SQL_C_SLONG, SQL_INTEGER,
			0, 0, &characterIDParam, 0, &characterIDInd);
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, g_sql);
			break;
		}

		l_sqlret = SQLBindParameter(hstmt, 3, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_VARCHAR,
			static_cast<SQLULEN>(contextLen), 0, const_cast<char*>(s.c_str()), static_cast<SQLLEN>(contextLen + 1), &contextLen);
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, g_sql);
			break;
		}

		l_sqlret = SQLBindParameter(hstmt, 4, SQL_PARAM_INPUT, SQL_C_SLONG, SQL_INTEGER,
			0, 0, &checksumParam, 0, &checksumInd);
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, g_sql);
			break;
		}

		l_sqlret = SQLExecute(hstmt);
		ToLogService("common", "LockItem exec completed. character_id={}, assigned_db_id={}, exec_result={}",
			iChaId, dwDropertyID, static_cast<int>(l_sqlret));
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, g_sql);
			break;
		}

		l_sqlret = SQLRowCount(hstmt, &affectedRows);
		if (!SQL_SUCCEEDED(l_sqlret))
		{
			handle_err(hstmt, SQL_HANDLE_STMT, l_sqlret, g_sql);
			break;
		}

		insertOk = affectedRows == 1;
	} while (0);

	if (!insertOk)
	{
		ToLogService("common", "LockItem failed: insert rejected or affected rows mismatch. character_id={}, assigned_db_id={}, exec_result={}, affected_rows={}",
			iChaId, dwDropertyID, static_cast<int>(l_sqlret), static_cast<long long>(affectedRows));
		sig->dwDBID = 0;
		rollback();
		return false;
	}
	if (!commit_tran())
	{
		ToLogService("common", "LockItem failed: commit_tran rejected. character_id={}, assigned_db_id={}",
			iChaId, dwDropertyID);
		sig->dwDBID = 0;
		rollback();
		return false;
	}
	ToLogService("common", "LockItem succeeded. character_id={}, assigned_db_id={}",
		iChaId, dwDropertyID);
	return true;
};

bool CTableItem::UnlockItem( SItemGrid* sig, int iChaId )
{
	CDbScratchScope dbScratchScope;
	ToLogService("common", "CTableItem::UnlockItem requested. has_item={}, current_db_id={}, character_id={}",
		sig ? 1 : 0, sig ? sig->dwDBID : 0, iChaId);
	ToLogService("common", "UnlockItem start. has_item={}, current_db_id={}, character_id={}",
		sig != nullptr, sig != nullptr ? sig->dwDBID : 0, iChaId);
	if(sig)
	{
		if (_snprintf_s(g_sql,sizeof(g_sql),_TRUNCATE, "delete from property where id =%d and atorID =%d",sig->dwDBID, iChaId ) < 0)
		{
			g_sql[0] = '\0';
			ToLogService("common", "UnlockItem failed: SQL build overflow. character_id={}, current_db_id={}",
				iChaId, sig->dwDBID);
			return false;
		}
		ToLogService("common", "UnlockItem SQL prepared. character_id={}, current_db_id={}, sql_length={}",
			iChaId, sig->dwDBID, strlen(g_sql));

		short sExec = exec_sql_direct( g_sql );
		ToLogService("common", "UnlockItem exec completed. character_id={}, current_db_id={}, exec_result={}",
			iChaId, sig->dwDBID, static_cast<int>(sExec));
		if (!DBOK(sExec))
		{
			ToLogService("common", "UnlockItem failed: execute rejected. character_id={}, current_db_id={}, exec_result={}",
				iChaId, sig->dwDBID, static_cast<int>(sExec));
			return false;
		}

		if (get_affected_rows() != 1)
		{
			ToLogService("common", "UnlockItem failed: affected rows mismatch. character_id={}, current_db_id={}, affected_rows={}",
				iChaId, sig->dwDBID, get_affected_rows());
			return false;
		}

		sig->dwDBID = 0;
		ToLogService("common", "UnlockItem succeeded. character_id={}, cleared_db_id=0", iChaId);
		return true;
	}
	ToLogService("common", "UnlockItem skipped: null item grid. character_id={}", iChaId);
	return false;
}

CGameDB game_db;
