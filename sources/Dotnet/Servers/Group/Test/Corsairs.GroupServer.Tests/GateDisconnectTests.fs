module Corsairs.GroupServer.Tests.GateDisconnectTests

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

let makePlaying actId chaId chaName gateAddr =
    let auth = makeAuthorized actId
    auth.Characters <- [| { ChaId = chaId; ChaName = chaName; Job = "Warrior"; Level = 1s; TypeId = 0s; EquipIds = [||]; Motto = ""; Icon = 0s; GuildId = 0; GuildPermission = 0u; ChatColour = 0u; Estop = false } |]
    let authWithGate = { auth with GateAddr = gateAddr }
    { Auth = authWithGate; CurrentChaIndex = 0; WorldChatTick = 0L; TradeChatTick = 0L; WhisperTick = 0L; ChangePassCooldown = 0L; ChatSessions = [||]; ChatSessionCount = 0; TeamId = 0; RefuseToMe = false; RefuseSess = false; IsCheat = false; ChatMoney = 0; TradeChatMoney = 0 }

/// Simulates the cleanup logic from GateServerSystem.OnGateDisconnected
let private simulateGateDisconnect (registry: PlayerRegistry) (gateIdx: int) =
    let gateAddr = uint32 (gateIdx + 1)
    for p in registry.GetAllPlayers() |> Seq.toArray do
        if p.IsPlaying && p.GateAddr = gateAddr then
            registry.ClearPlaying(p.GpAddr)
        if p.GateAddr = gateAddr then
            registry.Unregister(p.GpAddr)

// ── Tests ──

[<Fact>]
let ``Gate disconnect removes playing players from that gate`` () =
    let registry = PlayerRegistry(createLogger())
    let gateIdx = 2
    let gateAddr = uint32 (gateIdx + 1) // 3u

    // Player 1 on gate 2
    let gp1 = registry.AllocateGpAddr()
    let rec1 = PlayerRecord()
    rec1.State <- Playing_ (makePlaying 100u 1001 "Cha1" gateAddr)
    registry.Register(gp1, rec1)
    registry.UpdatePlaying(gp1, 1001, "Cha1")

    // Player 2 on gate 2
    let gp2 = registry.AllocateGpAddr()
    let rec2 = PlayerRecord()
    rec2.State <- Playing_ (makePlaying 101u 1002 "Cha2" gateAddr)
    registry.Register(gp2, rec2)
    registry.UpdatePlaying(gp2, 1002, "Cha2")

    // Verify both registered
    Xunit.Assert.Equal(2, registry.OnlineCount)
    Xunit.Assert.True(registry.TryGetByChaId(1001).IsSome)
    Xunit.Assert.True(registry.TryGetByChaId(1002).IsSome)

    // Simulate gate disconnect
    simulateGateDisconnect registry gateIdx

    // All players from gate 2 removed
    Xunit.Assert.Equal(0, registry.OnlineCount)
    Xunit.Assert.True(registry.TryGetByChaId(1001).IsNone)
    Xunit.Assert.True(registry.TryGetByChaId(1002).IsNone)
    Xunit.Assert.True(registry.TryGetByChaName("Cha1").IsNone)
    Xunit.Assert.True(registry.TryGetByChaName("Cha2").IsNone)

[<Fact>]
let ``Gate disconnect does not affect players from other gates`` () =
    let registry = PlayerRegistry(createLogger())
    let gate1Idx = 0
    let gate2Idx = 1
    let gate1Addr = uint32 (gate1Idx + 1) // 1u
    let gate2Addr = uint32 (gate2Idx + 1) // 2u

    // Player on gate 1
    let gp1 = registry.AllocateGpAddr()
    let rec1 = PlayerRecord()
    rec1.State <- Playing_ (makePlaying 200u 2001 "ChaGate1" gate1Addr)
    registry.Register(gp1, rec1)
    registry.UpdatePlaying(gp1, 2001, "ChaGate1")

    // Player on gate 2
    let gp2 = registry.AllocateGpAddr()
    let rec2 = PlayerRecord()
    rec2.State <- Playing_ (makePlaying 201u 2002 "ChaGate2" gate2Addr)
    registry.Register(gp2, rec2)
    registry.UpdatePlaying(gp2, 2002, "ChaGate2")

    // Disconnect gate 1
    simulateGateDisconnect registry gate1Idx

    // Only gate 2 player remains
    Xunit.Assert.Equal(1, registry.OnlineCount)
    Xunit.Assert.True(registry.TryGetByGpAddr(gp2).IsSome)
    Xunit.Assert.True(registry.TryGetByChaId(2002).IsSome)
    // Gate 1 player removed
    Xunit.Assert.True(registry.TryGetByGpAddr(gp1).IsNone)
    Xunit.Assert.True(registry.TryGetByChaId(2001).IsNone)

[<Fact>]
let ``Gate disconnect handles authorized (non-playing) players`` () =
    let registry = PlayerRegistry(createLogger())
    let gateIdx = 3
    let gateAddr = uint32 (gateIdx + 1) // 4u

    // Authorized (non-playing) player
    let gp = registry.AllocateGpAddr()
    let playerRec = PlayerRecord()
    let auth = { (makeAuthorized 300u) with GateAddr = gateAddr }
    playerRec.State <- Authorized_ auth
    registry.Register(gp, playerRec)

    Xunit.Assert.Equal(1, registry.OnlineCount)
    Xunit.Assert.False(playerRec.IsPlaying)

    // Simulate gate disconnect
    simulateGateDisconnect registry gateIdx

    // Authorized player also removed
    Xunit.Assert.Equal(0, registry.OnlineCount)
    Xunit.Assert.True(registry.TryGetByGpAddr(gp).IsNone)
    Xunit.Assert.True(registry.TryGetByActId(300u).IsNone)
