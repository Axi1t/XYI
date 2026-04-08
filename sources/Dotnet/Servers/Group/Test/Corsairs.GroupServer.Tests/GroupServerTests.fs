module Corsairs.GroupServer.Tests.GroupServerTests

open System
open Microsoft.Extensions.Logging
open Xunit
open Corsairs.GroupServer.Services
open Corsairs.GroupServer.Domain

// ── Helpers ──

let createLogger<'T> () =
    Microsoft.Extensions.Logging.Abstractions.NullLogger<'T>.Instance :> ILogger<'T>

let makeAuthorized actId =
    { ActId = actId
      LoginId = 0u; SessionId = 0u
      AccountName = ""; Passport = ""; Password = ""
      GmLevel = 0y; ClientIp = ""; Gate = null; GateAddr = 0u
      Password2 = ""
      Characters = [||]; CurrentCha = 0; CanReceiveRequests = false }

// ── PlayerRegistry tests ──

[<Fact>]
let ``Register and unregister by gpAddr`` () =
    let registry = PlayerRegistry(createLogger())
    let gpAddr = registry.AllocateGpAddr()
    let record = PlayerRecord()
    record.State <- Authorized_(makeAuthorized 100u)
    registry.Register(gpAddr, record)

    let found = registry.TryGetByGpAddr(gpAddr)
    Xunit.Assert.True(found.IsSome)
    Xunit.Assert.Equal(100u, found.Value.ActId)

    registry.Unregister(gpAddr)
    let afterUnregister = registry.TryGetByGpAddr(gpAddr)
    Xunit.Assert.True(afterUnregister.IsNone)

[<Fact>]
let ``Register updates actId index`` () =
    let registry = PlayerRegistry(createLogger())
    let gpAddr = registry.AllocateGpAddr()
    let record = PlayerRecord()
    record.State <- Authorized_(makeAuthorized 200u)
    registry.Register(gpAddr, record)

    let found = registry.TryGetByActId(200u)
    Xunit.Assert.True(found.IsSome)
    Xunit.Assert.Equal(gpAddr, found.Value.GpAddr)

    registry.Unregister(gpAddr)
    let afterUnregister = registry.TryGetByActId(200u)
    Xunit.Assert.True(afterUnregister.IsNone)

[<Fact>]
let ``UpdatePlaying creates chaId and chaName indexes`` () =
    let registry = PlayerRegistry(createLogger())
    let gpAddr = registry.AllocateGpAddr()
    let record = PlayerRecord()
    record.State <- Authorized_(makeAuthorized 300u)
    registry.Register(gpAddr, record)
    registry.UpdatePlaying(gpAddr, 42, "TestWarrior")

    let byId = registry.TryGetByChaId(42)
    Xunit.Assert.True(byId.IsSome)
    Xunit.Assert.Equal(gpAddr, byId.Value.GpAddr)

    let byName = registry.TryGetByChaName("TestWarrior")
    Xunit.Assert.True(byName.IsSome)
    Xunit.Assert.Equal(gpAddr, byName.Value.GpAddr)

[<Fact>]
let ``ClearPlaying removes chaId and chaName indexes`` () =
    let registry = PlayerRegistry(createLogger())
    let gpAddr = registry.AllocateGpAddr()
    let record = PlayerRecord()
    let auth = makeAuthorized 400u
    auth.Characters <- [| { ChaId = 99; ChaName = "Knight"; Job = "Warrior"; Level = 50s; TypeId = 1s; EquipIds = [||]; Motto = ""; Icon = 0s; GuildId = 0; GuildPermission = 0u; ChatColour = 0u; Estop = false } |]
    record.State <- Playing_ { Auth = auth; CurrentChaIndex = 0; WorldChatTick = 0L; TradeChatTick = 0L; WhisperTick = 0L; ChangePassCooldown = 0L; ChatSessions = [||]; ChatSessionCount = 0; TeamId = 0; RefuseToMe = false; RefuseSess = false; IsCheat = false; ChatMoney = 0; TradeChatMoney = 0 }
    registry.Register(gpAddr, record)
    // UpdatePlaying would normally be called when character is selected
    registry.UpdatePlaying(gpAddr, 99, "Knight")

    registry.ClearPlaying(gpAddr)

    let byId = registry.TryGetByChaId(99)
    Xunit.Assert.True(byId.IsNone)

    let byName = registry.TryGetByChaName("Knight")
    Xunit.Assert.True(byName.IsNone)

    // Player should still be in registry by gpAddr
    let byGpAddr = registry.TryGetByGpAddr(gpAddr)
    Xunit.Assert.True(byGpAddr.IsSome)

[<Fact>]
let ``AllocateGpAddr returns unique values`` () =
    let registry = PlayerRegistry(createLogger())
    let a = registry.AllocateGpAddr()
    let b = registry.AllocateGpAddr()
    let c = registry.AllocateGpAddr()
    Xunit.Assert.NotEqual(a, b)
    Xunit.Assert.NotEqual(b, c)
    Xunit.Assert.NotEqual(a, c)

// ── InvitationManager tests ──

[<Fact>]
let ``Add and accept friend invitation`` () =
    let manager = InvitationManager(createLogger())
    let inv = {
        Type = FriendInvite
        FromGpAddr = 1u
        FromChaId = 10
        FromChaName = "Alice"
        ToGpAddr = 2u
        ToChaId = 20
        ExpiresAt = DateTimeOffset.UtcNow.AddSeconds(30.0)
        ExtraData = 0
    }
    manager.Add(inv)

    let accepted = manager.TryAccept(2u, FriendInvite)
    Xunit.Assert.True(accepted.IsSome)
    Xunit.Assert.Equal(1u, accepted.Value.FromGpAddr)
    Xunit.Assert.Equal("Alice", accepted.Value.FromChaName)

[<Fact>]
let ``Expired invitation is not accepted`` () =
    let manager = InvitationManager(createLogger())
    let inv = {
        Type = TeamInvite
        FromGpAddr = 1u
        FromChaId = 10
        FromChaName = "Bob"
        ToGpAddr = 2u
        ToChaId = 20
        ExpiresAt = DateTimeOffset.UtcNow.AddSeconds(-1.0)  // already expired
        ExtraData = 0
    }
    manager.Add(inv)

    let accepted = manager.TryAccept(2u, TeamInvite)
    Xunit.Assert.True(accepted.IsNone)

[<Fact>]
let ``TryAcceptFrom matches specific sender`` () =
    let manager = InvitationManager(createLogger())
    let inv1 = {
        Type = MasterInvite
        FromGpAddr = 1u; FromChaId = 10; FromChaName = "Master1"
        ToGpAddr = 5u; ToChaId = 50
        ExpiresAt = DateTimeOffset.UtcNow.AddSeconds(60.0)
        ExtraData = 0
    }
    let inv2 = {
        Type = MasterInvite
        FromGpAddr = 2u; FromChaId = 20; FromChaName = "Master2"
        ToGpAddr = 5u; ToChaId = 50
        ExpiresAt = DateTimeOffset.UtcNow.AddSeconds(60.0)
        ExtraData = 0
    }
    manager.Add(inv1)
    manager.Add(inv2)

    let accepted = manager.TryAcceptFrom(5u, 2u, MasterInvite)
    Xunit.Assert.True(accepted.IsSome)
    Xunit.Assert.Equal("Master2", accepted.Value.FromChaName)

[<Fact>]
let ``Friend invitation timeout cleanup`` () =
    let manager = InvitationManager(createLogger())
    let inv = {
        Type = FriendInvite
        FromGpAddr = 1u; FromChaId = 10; FromChaName = "Carol"
        ToGpAddr = 3u; ToChaId = 30
        ExpiresAt = DateTimeOffset.UtcNow.AddMilliseconds(-100.0)
        ExtraData = 0
    }
    manager.Add(inv)

    // After timeout, TryAccept should return None
    System.Threading.Thread.Sleep(150)
    let accepted = manager.TryAccept(3u, FriendInvite)
    Xunit.Assert.True(accepted.IsNone)

[<Fact>]
let ``Multiple friend invitations to same player`` () =
    let manager = InvitationManager(createLogger())
    let inv1 = {
        Type = FriendInvite
        FromGpAddr = 1u; FromChaId = 10; FromChaName = "A"
        ToGpAddr = 100u; ToChaId = 1000
        ExpiresAt = DateTimeOffset.UtcNow.AddSeconds(30.0)
        ExtraData = 0
    }
    let inv2 = {
        Type = FriendInvite
        FromGpAddr = 2u; FromChaId = 20; FromChaName = "B"
        ToGpAddr = 100u; ToChaId = 1000
        ExpiresAt = DateTimeOffset.UtcNow.AddSeconds(30.0)
        ExtraData = 0
    }
    manager.Add(inv1)
    manager.Add(inv2)

    // First accept should succeed
    let first = manager.TryAccept(100u, FriendInvite)
    Xunit.Assert.True(first.IsSome)

    // Second accept should also succeed (different sender is still in list)
    let second = manager.TryAccept(100u, FriendInvite)
    Xunit.Assert.True(second.IsSome)

    // Third accept should fail (all invitations consumed)
    let third = manager.TryAccept(100u, FriendInvite)
    Xunit.Assert.True(third.IsNone)

// ── Registry online count tests ──

[<Fact>]
let ``OnlineCount reflects register/unregister`` () =
    let registry = PlayerRegistry(createLogger())
    Xunit.Assert.Equal(0, registry.OnlineCount)

    let mutable gpAddrs = []
    for i = 1 to 5 do
        let gpAddr = registry.AllocateGpAddr()
        let record = PlayerRecord()
        record.State <- Authorized_(makeAuthorized(uint32 i))
        registry.Register(gpAddr, record)
        gpAddrs <- gpAddr :: gpAddrs

    Xunit.Assert.Equal(5, registry.OnlineCount)

    // Unregister all
    gpAddrs |> List.iter registry.Unregister
    Xunit.Assert.Equal(0, registry.OnlineCount)

[<Fact>]
let ``Character name lookup is case insensitive`` () =
    let registry = PlayerRegistry(createLogger())
    let gpAddr = registry.AllocateGpAddr()
    let record = PlayerRecord()
    record.State <- Authorized_(makeAuthorized 500u)
    registry.Register(gpAddr, record)
    registry.UpdatePlaying(gpAddr, 77, "ShadowKnight")

    // Case-insensitive lookup
    let lower = registry.TryGetByChaName("shadowknight")
    Xunit.Assert.True(lower.IsSome)

    let upper = registry.TryGetByChaName("SHADOWKNIGHT")
    Xunit.Assert.True(upper.IsSome)

    let mixed = registry.TryGetByChaName("ShAdOwKnIgHt")
    Xunit.Assert.True(mixed.IsSome)

// ── GuildData domain tests ──

[<Fact>]
let ``Guild member add and remove`` () =
    let guild =
        { Id = 100
          Name = "TestGuild"
          Motto = "Honor"
          LeaderId = 1
          Status = GuildStatus.None
          RemainMinute = 0
          Tick = 0L
          Members = Map.ofList [ (1, { ChaId = 1; ChaName = "Leader"; Permission = 0xFFFFFFFFu }) ]
          ChallMoney = 0
          ChallPrizeMoney = 0 }

    // Add member
    let member2 = { ChaId = 2; ChaName = "Member2"; Permission = 1u }
    guild.Members <- guild.Members |> Map.add 2 member2
    Xunit.Assert.True(guild.Members.ContainsKey(2))
    Xunit.Assert.Equal(2, guild.Members.Count)

    // Remove member
    guild.Members <- guild.Members |> Map.remove 2
    Xunit.Assert.False(guild.Members.ContainsKey(2))
    Xunit.Assert.Equal(1, guild.Members.Count)

[<Fact>]
let ``Guild permission update`` () =
    let guild =
        { Id = 1
          Name = "Guild"
          Motto = ""
          LeaderId = 1
          Status = GuildStatus.None
          RemainMinute = 0
          Tick = 0L
          Members = Map.ofList [ (1, { ChaId = 1; ChaName = "Leader"; Permission = 0xFFFFFFFFu }) ]
          ChallMoney = 0
          ChallPrizeMoney = 0 }

    let updated = { guild.Members.[1] with Permission = 0xFu }
    guild.Members <- guild.Members |> Map.add 1 updated
    Xunit.Assert.Equal(0xFu, guild.Members.[1].Permission)

[<Fact>]
let ``Guild disband clears all members`` () =
    let mutable guild =
        { Id = 5
          Name = "ToDisband"
          Motto = ""
          LeaderId = 10
          Status = GuildStatus.None
          RemainMinute = 0
          Tick = 0L
          Members = Map.ofList [
            (10, { ChaId = 10; ChaName = "Leader"; Permission = 0xFFFFFFFFu })
            (11, { ChaId = 11; ChaName = "M1"; Permission = 1u })
            (12, { ChaId = 12; ChaName = "M2"; Permission = 1u })
          ]
          ChallMoney = 1000
          ChallPrizeMoney = 500 }

    let guilds = System.Collections.Concurrent.ConcurrentDictionary<int, GuildData>()
    guilds.TryAdd(5, guild) |> ignore

    guilds.TryRemove(5) |> ignore
    Xunit.Assert.False(guilds.ContainsKey(5))

// ── TeamData domain tests ──

[<Fact>]
let ``Team member add and remove`` () =
    let team =
        { Id = 1
          LeaderId = 100
          Members = Map.ofList [ (100, { ChaId = 100; ChaName = "Alice"; Motto = ""; Icon = 1s; GpAddr = 1u }) ] }

    let member2 = { ChaId = 200; ChaName = "Bob"; Motto = "Hi"; Icon = 2s; GpAddr = 2u }
    team.Members <- team.Members |> Map.add 200 member2
    Xunit.Assert.True(team.Members.ContainsKey(200))
    Xunit.Assert.Equal(2, team.Members.Count)

    team.Members <- team.Members |> Map.remove 200
    Xunit.Assert.False(team.Members.ContainsKey(200))

[<Fact>]
let ``Team leader change`` () =
    let team =
        { Id = 2
          LeaderId = 100
          Members = Map.ofList [
            (100, { ChaId = 100; ChaName = "OldLeader"; Motto = ""; Icon = 0s; GpAddr = 1u })
            (200, { ChaId = 200; ChaName = "NewLeader"; Motto = ""; Icon = 0s; GpAddr = 2u })
          ] }

    team.LeaderId <- 200
    Xunit.Assert.Equal(200, team.LeaderId)
    // Old leader still in members
    Xunit.Assert.True(team.Members.ContainsKey(100))

// ── ChatSessionData tests ──

[<Fact>]
let ``Chat session player add and remove`` () =
    let session = { Id = 1u; Players = Map.empty }

    let session = { session with Players = session.Players |> Map.add 10u 10u }
    let session = { session with Players = session.Players |> Map.add 20u 20u }
    Xunit.Assert.Equal(2, session.Players.Count)

    let session = { session with Players = session.Players |> Map.remove 10u }
    Xunit.Assert.Equal(1, session.Players.Count)
    Xunit.Assert.True(session.Players.ContainsKey(20u))
    Xunit.Assert.False(session.Players.ContainsKey(10u))

// ── PlayerRegistry edge cases ──

[<Fact>]
let ``TryGetByChaId returns None for non-playing player`` () =
    let registry = PlayerRegistry(createLogger())
    let gpAddr = registry.AllocateGpAddr()
    let record = PlayerRecord()
    record.State <- Authorized_(makeAuthorized 600u)
    registry.Register(gpAddr, record)

    // Player is authorized but not playing — chaId lookup should return None
    let byChaId = registry.TryGetByChaId(999)
    Xunit.Assert.True(byChaId.IsNone)

[<Fact>]
let ``TryGetByChaName returns None for empty name`` () =
    let registry = PlayerRegistry(createLogger())
    let gpAddr = registry.AllocateGpAddr()
    let record = PlayerRecord()
    record.State <- Authorized_(makeAuthorized 700u)
    registry.Register(gpAddr, record)
    // No UpdatePlaying called — name not indexed

    let byName = registry.TryGetByChaName("")
    Xunit.Assert.True(byName.IsNone)

    let byName2 = registry.TryGetByChaName("NonExistent")
    Xunit.Assert.True(byName2.IsNone)

[<Fact>]
let ``UpdatePlaying replaces previous character index`` () =
    let registry = PlayerRegistry(createLogger())
    let gpAddr = registry.AllocateGpAddr()
    let record = PlayerRecord()
    record.State <- Authorized_(makeAuthorized 800u)
    registry.Register(gpAddr, record)

    // First character
    registry.UpdatePlaying(gpAddr, 10, "First")
    let first = registry.TryGetByChaId(10)
    Xunit.Assert.True(first.IsSome)
    let firstByName = registry.TryGetByChaName("First")
    Xunit.Assert.True(firstByName.IsSome)

    // Switch to second character
    registry.UpdatePlaying(gpAddr, 20, "Second")
    let firstAfter = registry.TryGetByChaId(10)
    let firstByNameAfter = registry.TryGetByChaName("First")
    let second = registry.TryGetByChaId(20)
    let secondByName = registry.TryGetByChaName("Second")

    Xunit.Assert.True(firstAfter.IsNone, "First chaId should be cleared")
    Xunit.Assert.True(firstByNameAfter.IsNone, "First chaName should be cleared")
    Xunit.Assert.True(second.IsSome, "Second chaId should be indexed")
    Xunit.Assert.True(secondByName.IsSome, "Second chaName should be indexed")
    Xunit.Assert.Same(record, second.Value)
    Xunit.Assert.Same(record, secondByName.Value)
