## XYI Server Export

Этот репозиторий содержит серверный срез из `TalesOfPirate-draft`.

Включено:
- `server/` — серверные конфиги, батники, скрипты и ресурсы без runtime binaries.
- `mssql/` — SQL bootstrap и связанные серверные скрипты.
- `sources/Server/` — C++ `GameServer` source tree.
- `sources/Dotnet/Servers/` — `.NET` серверы `Account`, `Gate`, `Group` и их tests.
- `sources/Dotnet/Shared/` — общие `.NET` библиотеки, на которые ссылаются серверы.
- `sources/Dotnet/Tools/Corsairs.Account.MySqlSmoke/` — smoke tool для account server.
- `sources/Libraries/` — набор C++ библиотек, которые требуются серверной части:
  - `Server`
  - `common`
  - `Util`
  - `LuaJIT`
  - `LuaBridge`
  - `ICUHelper`
  - `icu`
  - `Cryptopp`
  - `CorsairsNet`
  - `EncLib`
- `.env.example` — пример обязательных переменных окружения.

Не включено:
- клиент, движок и client-only библиотеки;
- собранные `exe/dll/pdb`;
- `.NET` `bin/obj`;
- локальные логи и временные артефакты сборки.
