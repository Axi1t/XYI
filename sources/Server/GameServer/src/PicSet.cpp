#include "stdafx.h"
#include "PicSet.h"
#include "util2.h"
#include <bcrypt.h>
#include <limits>
#include <random>

#pragma comment(lib, "bcrypt.lib")

namespace
{
	bool SecureRandomIndex(int maxExclusive, int& result)
	{
		if (maxExclusive <= 0)
			return false;

		const unsigned int range = static_cast<unsigned int>(maxExclusive);
		const unsigned int maxRandom = (std::numeric_limits<unsigned int>::max)();
		const unsigned int limit = maxRandom - (maxRandom % range);
		unsigned int randomValue = 0;

		do
		{
			if (!BCRYPT_SUCCESS(BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&randomValue),
				sizeof(randomValue), BCRYPT_USE_SYSTEM_PREFERRED_RNG)))
			{
				return false;
			}
		} while (randomValue >= limit);

		result = static_cast<int>(randomValue % range);
		return true;
	}
}

CPicSet::CPicSet()
{
}

CPicSet::~CPicSet()
{
	m_mapList.clear();
}

bool CPicSet::init()
{
	// Очистить предыдущее состояние при повторном вызове
	m_mapList.clear();

	char ids[] = {'2', '3', '4', '5', '6', '7', '9', 'A', 'C', 'E', 'F', 'H', 'K', 'L', 'M', 'N', 'P', 'R', 'T', 'U', 'V', 'X', 'Y', 'Z'};
	static_assert(sizeof(ids) == ID_MAX, "IDs array size must match ID_MAX");
	static_assert(sizeof(m_ids) == ID_MAX, "m_ids array size must match ID_MAX");
	memcpy(m_ids, ids, ID_MAX);

	for(int i = 0; i < ID_MAX; i++)
	{
		std::ostringstream oss;
		oss << "Pic/" << ids[i] << ids[i] << ".bmp";
		const char* pszPath = GetResPath(oss.str().c_str());
		if (!pszPath)
		{
			// Очистить уже созданные объекты
			m_mapList.clear();
			return false;
		}
		std::string strFilename = pszPath;
		auto pPic = std::make_unique<CPicture>(strFilename);
		if(pPic->LoadImg())
		{
			pPic->SetID(ids[i]);
			m_mapList.emplace(ids[i], std::move(pPic));
		}
		else
		{
			// Очистить уже добавленные объекты
			m_mapList.clear();
			ToLogService("errors", LogLevel::Error, "Failed to load CAPTCHA image: Pic/{}{}.bmp", ids[i], ids[i]);
			return false;
		}
	}

	return true;
}

char CPicSet::RandGetID()
{
	int index = 0;
	if (!SecureRandomIndex(ID_MAX, index))
	{
		ToLogService("errors", LogLevel::Fatal, "CAPTCHA RNG failure - security compromised, using fallback");
		// Fallback: используем std::random_device (менее безопасно, но лучше чем всегда возвращать первый символ)
		std::random_device rd;
		index = rd() % ID_MAX;
	}
	return m_ids[index];
}

CPicture *CPicSet::GetPicture(char id) const
{
	auto it = m_mapList.find(id);
	if(it != m_mapList.end())
		return it->second.get();
	return nullptr;
}
