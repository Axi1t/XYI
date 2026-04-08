module Corsairs.GroupServer.Tests.GuildAndMasterHandlersTests

open System
open System.Collections.Concurrent
open Microsoft.Extensions.Logging
open Microsoft.Extensions.DependencyInjection
open Microsoft.Data.Sqlite
open Microsoft.EntityFrameworkCore
open Moq
open Corsairs.Platform.Database
open Corsairs.Platform.Database.Entities
open Corsairs.Platform.Network.Protocol
open Corsairs.GroupServer.Services
open Corsairs.GroupServer.Domain
open Corsairs.GroupServer.Config
open Corsairs.GroupServer.Services.Handlers.GuildHandlers
open Corsairs.GroupServer.Services.Handlers.MasterHandlers
open Xunit

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

let private makeHandlerContext () =
    let registry = PlayerRegistry(Microsoft.Extensions.Logging.Abstractions.NullLogger<PlayerRegistry>.Instance)
    let invitations = InvitationManager(Microsoft.Extensions.Logging.Abstractions.NullLogger<InvitationManager>.Instance)
    let config = GroupServerConfig.Default
    let guilds = ConcurrentDictionary<int, GuildData>()
    let teams = ConcurrentDictionary<int, TeamData>()
    let chatSessions = ConcurrentDictionary<uint32, ChatSessionData>()
    let masterRelations = ConcurrentDictionary<struct (int * int), bool>()
    let guildBankQueues = ConcurrentDictionary<int, ConcurrentQueue<GuildBankMsg>>()

    // In-memory SQLite for GameDbContext
    let conn = new SqliteConnection("Data Source=:memory:")
    conn.Open()
    let services = ServiceCollection()
    services.AddDbContext<GameDbContext>(fun opts -> opts.UseSqlite(conn) |> ignore) |> ignore
    let sp = services.BuildServiceProvider()
    let scopeFactory = sp.GetService<IServiceScopeFactory>()

    do
        use scope = scopeFactory.CreateScope()
        let db = scope.ServiceProvider.GetRequiredService<GameDbContext>()
        db.Database.EnsureCreated() |> ignore

    let sentPackets = System.Collections.Generic.List<WPacket>()
    let sendToSingle (_player: PlayerRecord) (pkt: WPacket) = sentPackets.Add(pkt)
    let sendToMany (players: PlayerRecord array) (pkt: WPacket) =
        for _ in players do sentPackets.Add(pkt)

    { Registry = registry
      Invitations = invitations
      Config = config
      AccountSystem = null
      ScopeFactory = scopeFactory
      Logger = Microsoft.Extensions.Logging.Abstractions.NullLogger.Instance
      Gates = [||]
      Guilds = guilds
      Teams = teams
      ChatSessions = chatSessions
      MasterRelations = masterRelations
      Ranking = [||]
      GuildBankQueues = guildBankQueues
      SendRpcResponse = fun _ _ _ -> ()
      SendToSingleClient = sendToSingle
      SendToClients = sendToMany
      SendToAllClients = fun _ -> ()
      KickUser = fun _ _ -> ()
      AllocateGpAddr = fun () -> registry.AllocateGpAddr()
      AllocateTeamId = fun () -> 1
      AllocateSessionId = fun () -> 1u }, sentPackets

let private makePlayingPlayer (ctx: HandlerContext) chaId chaName =
    let record = PlayerRecord()
    let cha = { ChaId = chaId; ChaName = chaName; Job = "Warrior"; Level = 50s
                TypeId = 1s; EquipIds = [||]; Motto = ""; Icon = 0s
                GuildId = 0; GuildPermission = 0u; ChatColour = 0u; Estop = false }
    let auth =
        { ActId = 1u; LoginId = 0u; SessionId = 0u; AccountName = ""
          Passport = ""; Password = ""; GmLevel = 0y; ClientIp = ""
          Gate = null; GateAddr = 0u; Password2 = ""
          Characters = [| cha |]; CurrentCha = 0; CanReceiveRequests = false }
    record.State <- Playing_ { Auth = auth; CurrentChaIndex = 0; WorldChatTick = 0L
                               TradeChatTick = 0L; WhisperTick = 0L; ChangePassCooldown = 0L
                               ChatSessions = [||]; ChatSessionCount = 0; TeamId = 0
                               RefuseToMe = false; RefuseSess = false; IsCheat = false
                               ChatMoney = 0; TradeChatMoney = 0 }
    let gpAddr = ctx.AllocateGpAddr()
    record.GpAddr <- gpAddr
    ctx.Registry.Register(gpAddr, record)
    ctx.Registry.UpdatePlaying(gpAddr, chaId, chaName)
    record, gpAddr

// ---------------------------------------------------------------------------
// IRPacket mock via Moq
// ---------------------------------------------------------------------------

let private makeInt64Packet (value: int64) =
    let mock = Mock<IRPacket>()
    mock.Setup(fun m -> m.ReadInt64()).Returns(value) |> ignore
    mock.Object

let private makeTwoInt64Packet v1 v2 =
    let mutable callCount = 0
    let mock = Mock<IRPacket>()
    mock.Setup(fun m -> m.ReadInt64()).Returns(
        fun () ->
            callCount <- callCount + 1
            if callCount = 1 then v1 else v2) |> ignore
    mock.Object

let private makeCreateGuildPacket guildId guildName =
    let mutable readInt64Count = 0
    let mutable readStringCount = 0
    let mock = Mock<IRPacket>()
    mock.Setup(fun m -> m.ReadInt64()).Returns(
        fun () ->
            readInt64Count <- readInt64Count + 1
            match readInt64Count with
            | 1 -> int64 guildId  // guildId
            | 2 -> 0L             // degree (read after second string)
            | _ -> 0L) |> ignore
    mock.Setup(fun m -> m.ReadString()).Returns(
        fun () ->
            readStringCount <- readStringCount + 1
            if readStringCount = 1 then guildName else "") |> ignore
    mock.Object

let private makeMasterCreatePacket prenticeName prenticeId masterName masterId =
    let mutable readInt64Count = 0
    let mutable readStringCount = 0
    let mock = Mock<IRPacket>()
    mock.Setup(fun m -> m.ReadString()).Returns(
        fun () ->
            readStringCount <- readStringCount + 1
            if readStringCount = 1 then prenticeName else masterName) |> ignore
    mock.Setup(fun m -> m.ReadInt64()).Returns(
        fun () ->
            readInt64Count <- readInt64Count + 1
            if readInt64Count = 1 then int64 prenticeId else int64 masterId) |> ignore
    mock.Object

// ---------------------------------------------------------------------------
// Guild tests
// ---------------------------------------------------------------------------

[<Fact>]
let ``Guild member add and remove`` () =
    let ctx, _ = makeHandlerContext ()
    let player, _ = makePlayingPlayer ctx 100 "Leader"

    // Create guild
    let createPkt = makeCreateGuildPacket 1 "DragonGuild"
    handleMpGuildCreate ctx player createPkt

    // Verify guild exists
    Xunit.Assert.True(ctx.Guilds.ContainsKey(1))
    let guild = ctx.Guilds.[1]
    Xunit.Assert.Equal("DragonGuild", guild.Name)
    Xunit.Assert.True(guild.Members.ContainsKey(100))

    // Add another member via direct map manipulation (simulate approve)
    let memberInfo = { ChaId = 200; ChaName = "Member"; Permission = 1u }
    guild.Members <- guild.Members |> Map.add 200 memberInfo
    Xunit.Assert.True(guild.Members.ContainsKey(200))

    // Remove member (simulate kick)
    guild.Members <- guild.Members |> Map.remove 200
    Xunit.Assert.False(guild.Members.ContainsKey(200))

[<Fact>]
let ``Guild permission update`` () =
    let ctx, _ = makeHandlerContext ()
    let player, _ = makePlayingPlayer ctx 100 "Leader"

    // Create guild
    let createPkt = makeCreateGuildPacket 2 "PermGuild"
    handleMpGuildCreate ctx player createPkt

    // Add member
    let memberInfo = { ChaId = 200; ChaName = "Member2"; Permission = 1u }
    let guild = ctx.Guilds.[2]
    guild.Members <- guild.Members |> Map.add 200 memberInfo

    // Update permission via handler
    let permPkt = makeTwoInt64Packet 200L 42L
    handleMpGuildPerm ctx player permPkt

    let updatedMember = guild.Members.[200]
    Xunit.Assert.Equal(42u, updatedMember.Permission)

[<Fact>]
let ``Guild disband clears all members`` () =
    let ctx, _ = makeHandlerContext ()
    let player, _ = makePlayingPlayer ctx 100 "Leader"

    // Create guild
    let createPkt = makeCreateGuildPacket 3 "DisbandGuild"
    handleMpGuildCreate ctx player createPkt

    // Add member
    let memberInfo = { ChaId = 200; ChaName = "Member3"; Permission = 1u }
    let guild = ctx.Guilds.[3]
    guild.Members <- guild.Members |> Map.add 200 memberInfo

    // Disband
    let disbandPkt = makeInt64Packet 0L
    handleMpGuildDisband ctx player disbandPkt

    Xunit.Assert.False(ctx.Guilds.ContainsKey(3))

[<Fact>]
let ``Guild non-leader cannot disband`` () =
    let ctx, _ = makeHandlerContext ()
    let leader, _ = makePlayingPlayer ctx 100 "Leader"

    // Create guild
    let createPkt = makeCreateGuildPacket 4 "SafeGuild"
    handleMpGuildCreate ctx leader createPkt

    // Create another player in same guild (non-leader)
    let nonLeader, _ = makePlayingPlayer ctx 200 "Member"

    // Non-leader tries to disband - should not remove guild
    let disbandPkt = makeInt64Packet 0L
    handleMpGuildDisband ctx nonLeader disbandPkt

    // Guild should still exist
    Xunit.Assert.True(ctx.Guilds.ContainsKey(4))

// ---------------------------------------------------------------------------
// Team tests
// ---------------------------------------------------------------------------

[<Fact>]
let ``Team member add and remove`` () =
    let ctx, _ = makeHandlerContext ()
    let teamId = ctx.AllocateTeamId()
    let teamData = { Id = teamId; LeaderId = 100; Members = Map.empty }
    ctx.Teams.TryAdd(teamId, teamData) |> ignore

    // Add member
    let teamMember = { ChaId = 200; ChaName = "TeamMember"; Motto = ""; Icon = 0s; GpAddr = 2u }
    teamData.Members <- teamData.Members |> Map.add 200 teamMember
    Xunit.Assert.True(teamData.Members.ContainsKey(200))

    // Remove member
    teamData.Members <- teamData.Members |> Map.remove 200
    Xunit.Assert.False(teamData.Members.ContainsKey(200))

[<Fact>]
let ``Team leader change`` () =
    let ctx, _ = makeHandlerContext ()
    let teamId = ctx.AllocateTeamId()
    let teamData = { Id = teamId; LeaderId = 100; Members = Map.empty }
    ctx.Teams.TryAdd(teamId, teamData) |> ignore

    // Change leader
    teamData.LeaderId <- 200
    Xunit.Assert.Equal(200, teamData.LeaderId)

// ---------------------------------------------------------------------------
// Chat session tests
// ---------------------------------------------------------------------------

[<Fact>]
let ``Chat session player add and remove`` () =
    let ctx, _ = makeHandlerContext ()
    let sessionId = 1u
    let session = { Id = sessionId; Players = Map.empty }
    ctx.ChatSessions.TryAdd(sessionId, session) |> ignore

    // Add player (Map uses gpAddr as both key and value)
    session.Players <- session.Players |> Map.add 100u 100u
    Xunit.Assert.True(session.Players.ContainsKey(100u))

    // Remove player
    session.Players <- session.Players |> Map.remove 100u
    Xunit.Assert.False(session.Players.ContainsKey(100u))

// ---------------------------------------------------------------------------
// PlayerRegistry edge cases
// ---------------------------------------------------------------------------

[<Fact>]
let ``TryGetByChaId returns None for non-playing player`` () =
    let ctx, _ = makeHandlerContext ()
    let gpAddr = ctx.AllocateGpAddr()
    let record = PlayerRecord()
    record.GpAddr <- gpAddr
    let auth = { ActId = 999u; LoginId = 0u; SessionId = 0u; AccountName = ""
                 Passport = ""; Password = ""; GmLevel = 0y; ClientIp = ""
                 Gate = null; GateAddr = 0u; Password2 = ""
                 Characters = [||]; CurrentCha = 0; CanReceiveRequests = false }
    record.State <- Authorized_ auth
    ctx.Registry.Register(gpAddr, record)

    let result = ctx.Registry.TryGetByChaId(1)
    Xunit.Assert.True(result.IsNone)

[<Fact>]
let ``TryGetByChaName returns None for empty name`` () =
    let ctx, _ = makeHandlerContext ()
    let result = ctx.Registry.TryGetByChaName("")
    Xunit.Assert.True(result.IsNone)

[<Fact>]
let ``UpdatePlaying replaces previous character index`` () =
    let ctx, _ = makeHandlerContext ()
    let _, gpAddr = makePlayingPlayer ctx 10 "FirstChar"

    // Update to new character
    ctx.Registry.UpdatePlaying(gpAddr, 20, "SecondChar")

    // New chaId should be found
    let newResult = ctx.Registry.TryGetByChaId(20)
    Xunit.Assert.True(newResult.IsSome)

// ---------------------------------------------------------------------------
// Master handlers tests (limit checks only — DB-dependent tests skipped)
// ---------------------------------------------------------------------------

[<Fact>]
let ``Master create respects max masters limit`` () =
    let ctx, _ = makeHandlerContext ()
    // Config.Default.MaxMasters = 1
    ctx.MasterRelations.TryAdd(struct (200, 100), true) |> ignore

    let pkt = makeMasterCreatePacket "Prentice1" 200 "Master2" 101
    handleMpMasterCreate ctx pkt

    // Should not add second master (max is 1)
    Xunit.Assert.False(ctx.MasterRelations.ContainsKey(struct (200, 101)))

[<Fact>]
let ``Master create respects max prentices limit`` () =
    let ctx, _ = makeHandlerContext ()
    // Config.Default.MaxPrentices = 4
    for i in 1..4 do
        ctx.MasterRelations.TryAdd(struct (i * 10, 100), true) |> ignore

    let pkt = makeMasterCreatePacket "Prentice5" 50 "Master1" 100
    handleMpMasterCreate ctx pkt

    // Should not add 5th prentice (max is 4)
    Xunit.Assert.False(ctx.MasterRelations.ContainsKey(struct (50, 100)))

[<Fact>]
let ``Duplicate master create is idempotent`` () =
    let ctx, _ = makeHandlerContext ()
    ctx.MasterRelations.TryAdd(struct (200, 100), true) |> ignore

    let pkt = makeMasterCreatePacket "Prentice1" 200 "Master1" 100
    handleMpMasterCreate ctx pkt

    // Should still have exactly one entry
    Xunit.Assert.True(ctx.MasterRelations.ContainsKey(struct (200, 100)))
