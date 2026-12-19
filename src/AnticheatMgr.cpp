/*
 *MIT License
 *
 *Copyright (c) 2023 Azerothcore
 *
 *Permission is hereby granted, free of charge, to any person obtaining a copy
 *of this software and associated documentation files (the "Software"), to deal
 *in the Software without restriction, including without limitation the rights
 *to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 *copies of the Software, and to permit persons to whom the Software is
 *furnished to do so, subject to the following conditions:
 *
 *The above copyright notice and this permission notice shall be included in all
 *copies or substantial portions of the Software.
 *
 *THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 *IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 *FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 *AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 *LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 *OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 *SOFTWARE.
 */

#include "AnticheatMgr.h"
#include "BanMgr.h"
#include "Chat.h"
#include "GameObject.h"
#include "GameTime.h"
#include "Log.h"
#include "Player.h"
#include "Configuration/Config.h"
#include "SpellAuras.h"
#include "StringFormat.h"
#include "DatabaseEnv.h"
#include "WorldSessionMgr.h"

constexpr uint64 ESCALATION_MAGIC_SHIFT = 48;
constexpr uint64 ESCALATION_MAGIC_VAL   = 0x5AC1ULL;

static uint64 PackEscalationState(uint32 kickCount, uint32 jailCount, uint32 banCount)
{
    return (ESCALATION_MAGIC_VAL << ESCALATION_MAGIC_SHIFT)
        | (uint64(std::min<uint32>(banCount, 0xFFFFu)) << 32)
        | (uint64(std::min<uint32>(jailCount, 0xFFFFu)) << 16)
        | uint64(std::min<uint32>(kickCount, 0xFFFFu));
}

static void UnpackEscalationState(uint64 raw, uint32& kickCount, uint32& jailCount, uint32& banCount)
{
    if ((raw >> ESCALATION_MAGIC_SHIFT) == ESCALATION_MAGIC_VAL)
    {
        kickCount = static_cast<uint32>(raw & 0xFFFFu);
        jailCount = static_cast<uint32>((raw >> 16) & 0xFFFFu);
        banCount = static_cast<uint32>((raw >> 32) & 0xFFFFu);
    }
    else
    {
        kickCount = 0;
        jailCount = 0;
        banCount = 0;
    }
}

static bool HasAnyReports(AnticheatData const& data)
{
    return data.GetTotalReports() > 0 || data.GetKickCount() > 0 || data.GetJailCount() > 0 || data.GetBanCount() > 0;
}

enum Spells : uint32
{
    BLINK_COOLDOWN_REDUCTION = 23025,       // Reduces Blink cooldown by 2 seconds.
    GLYPH_OF_BLINK = 56365,                 // Increases Blink distance by 5 yards.
    FILTHY_TRICKS_RANK_1 = 58414,           // Reduces Shadowstep cooldown by 5 seconds.
    FILTHY_TRICKS_RANK_2 = 58415,           // Reduces Shadowstep cooldown by 10 seconds.
    SHACKLES = 38505,
    LFG_SPELL_DUNGEON_DESERTER = 71041,
    BG_SPELL_DESERTER = 26013,
    SILENCED = 23207,
    RESURRECTION_SICKNESS = 15007
};

AnticheatMgr::AnticheatMgr()
{
}

AnticheatMgr::~AnticheatMgr()
{
    m_Players.clear();
}

void AnticheatMgr::DoToAllGMs(std::function<void(Player*)> exec)
{
    WorldSessionMgr::SessionMap const& sessionMap = sWorldSessionMgr->GetAllSessions();
    for (WorldSessionMgr::SessionMap::const_iterator itr = sessionMap.begin(); itr != sessionMap.end(); ++itr)
        if (Player* player = itr->second->GetPlayer())
            if (!AccountMgr::IsPlayerAccount(player->GetSession()->GetSecurity()) && player->IsInWorld())
                exec(player);
}

void AnticheatMgr::StartHackDetection(Player* player, MovementInfo const& movementInfo, uint32 opcode)
{
    if (!m_enabled || player->IsGameMaster())
        return;

    AnticheatData& data = m_Players[player->GetGUID()];
    uint32 const nowMs = getMSTime();

    if (player->IsInFlight() || player->GetTransport() || player->GetVehicle())
    {
        data.ResetSpeedBase();
        data.lastMoveServerTimeMs = nowMs;
        data.SetLastInformations(movementInfo, opcode, player->GetMapId());
        return;
    }

    //例外释放技能瞬间一次，用于没有持续光环的瞬发技能。带光环的技能建议用对应检测内的光环白名单，避免误判可覆盖整个光环时间段
    if (data.GetJustUsedMovementSpell())
    {
        data.SetJustUsedMovementSpell(false);
        data.ResetSpeedBase();
        data.lastMoveServerTimeMs = nowMs;
        data.SetLastInformations(movementInfo, opcode, player->GetMapId());
        return;
    }

    // The server may have moved the player since the last packet (e.g. a near teleport to a graveyard): measure from the server position.
    if (!player->IsBeingTeleported() && data.GetLastMapId() == player->GetMapId())
    {
        if (player->GetExactDistSq(data.GetLastMovementInfo().pos) > 1.0f)
            data.ResetSpeedBase();
        data.SetPosition(player->GetPositionX(), player->GetPositionY(), player->GetPositionZ(), player->GetOrientation(), player->GetMapId());
    }

    // Capture before TeleportHackDetection clears CanTeleport(), so SpeedHackDetection and IgnoreControl still see it.
    bool const canTeleport = player->CanTeleport();
    uint8 const liquidStatus = player->GetLiquidData().Status;
    Position const& lastPos = data.GetLastMovementInfo().pos;
    bool const moved2d = (movementInfo.pos.GetPositionX() != lastPos.GetPositionX() || movementInfo.pos.GetPositionY() != lastPos.GetPositionY());

    // Run SpeedHack before TeleportHack so dismount/airborne grace is latched before packet-loss recovery checks.
    SpeedHackDetection(player, data, movementInfo, opcode, canTeleport, nowMs);
    TeleportHackDetection(player, movementInfo, data, nowMs);
    FlyHackDetection(player, movementInfo, data);
    JumpHackDetection(player, movementInfo, opcode, data, moved2d);
    TeleportPlaneHackDetection(player, movementInfo, opcode, data, liquidStatus, moved2d);
    ClimbHackDetection(player, movementInfo, opcode, data);
    IgnoreControlHackDetection(player, movementInfo, opcode, data, canTeleport, nowMs);
    GravityHackDetection(player, movementInfo, data);
    if (liquidStatus == LIQUID_MAP_WATER_WALK)
    {
        WalkOnWaterHackDetection(player, movementInfo, data, liquidStatus, moved2d);
    }
    else
    {
        ZAxisHackDetection(player, movementInfo, data, liquidStatus, moved2d);
    }
    if (liquidStatus == LIQUID_MAP_UNDER_WATER)
    {
        AntiSwimHackDetection(player, movementInfo, opcode, data, liquidStatus);
    }
    AntiKnockBackHackDetection(player, movementInfo, data);
    NoFallDamageDetection(player, movementInfo, data, liquidStatus);
    if (Battleground* bg = player->GetBattleground())
    {
        if (bg->GetStatus() == STATUS_WAIT_JOIN)
        {
            BGStartExploit(player, movementInfo, data);
        }
    }
    data.lastMoveServerTimeMs = nowMs;
    data.SetLastInformations(movementInfo, opcode, player->GetMapId());
}

void AnticheatMgr::SendMiddleScreenGMMessage(std::string str)
{
    WorldPacket data(SMSG_NOTIFICATION, str.size() + 1);
    data << str;
    sWorldSessionMgr->SendGlobalGMMessage(&data);
}

const char* AnticheatMgr::GetReportNameFromReportType(ReportTypes reportType)
{
    switch (reportType)
    {
        case SPEED_HACK_REPORT:
            return "加速";
        case FLY_HACK_REPORT:
            return "飞行";
        case WALK_WATER_HACK_REPORT:
            return "水上行走";
        case JUMP_HACK_REPORT:
            return "连跳";
        case TELEPORT_PLANE_HACK_REPORT:
            return "平面瞬移";
        case CLIMB_HACK_REPORT:
            return "爬墙";
        case TELEPORT_HACK_REPORT:
            return "瞬移";
        case IGNORE_CONTROL_REPORT:
            return "无视控制";
        case ZAXIS_HACK_REPORT:
            return "忽略Z轴";
        case ANTISWIM_HACK_REPORT:
            return "反游泳";
        case GRAVITY_HACK_REPORT:
            return "反重力";
        case ANTIKNOCK_BACK_HACK_REPORT:
            return "反击退";
        case NO_FALL_DAMAGE_HACK_REPORT:
            return "免摔伤";
        case OP_ACK_HACK_REPORT:
            return "封包ACK异常";
        default:
            return "未知";
    }
}

uint32 AnticheatMgr::GetAlertFrequencyConfigFromReportType(ReportTypes reportType) const
{
    if (reportType < OP_ACK_HACK_REPORT)
        return m_alertFrequencies[reportType];
    return 1;
}

void AnticheatMgr::BuildAndSendReportToIngameGameMasters(Player* player, AnticheatData const& data, ReportTypes reportType, Optional<MovementInfo> const& optMovementInfo, float speedRate, float clientSpeedRate, std::string const& extraInfo)
{
    uint32 const counter = data.GetTypeReports(reportType);
    uint32 const totalReports = data.GetTotalReports();
    uint32 const alertFreq = GetAlertFrequencyConfigFromReportType(reportType);

    // Always alert on the 1st trigger, then every alertFreq triggers (e.g. N=5 -> #1, #6, #11, ...).
    if (counter > 0 && (counter - 1) % alertFreq == 0)
    {
        const char* reportName = GetReportNameFromReportType(reportType);
        SendMiddleScreenGMMessage("|cFF00FFFF[|cFF60FF00" + player->GetName() + "|cFF00FFFF] 疑似外挂！类型: " + reportName + " (第" + std::to_string(counter) + "次)");

        uint32 latency = player->GetSession()->GetLatency();
        std::string const& playerName = player->GetName();
        std::string goXYZ = ".go xyz " + std::to_string(player->GetPositionX()) + " " + std::to_string(player->GetPositionY()) + " " + std::to_string(player->GetPositionZ() + 1.0f) + " " + std::to_string(player->GetMapId()) + " " + std::to_string(player->GetOrientation());
        if (optMovementInfo.has_value())
        {
            Position lastPosition = data.GetLastMovementInfo().pos;
            Position position = optMovementInfo.value().pos;
            float xDiff = lastPosition.GetPositionX() - position.GetPositionX();
            float yDiff = lastPosition.GetPositionY() - position.GetPositionY();
            float zDiff = lastPosition.GetPositionZ() - position.GetPositionZ();
            LOG_INFO("anticheat.module", "AnticheatMgr:: {} detected player {} ({}) #{} (total: {}) - Measured {:.2f} vs Allowed {:.2f}{} - Latency: {} ms - IP: {} - GPS Diff X: {:.2f} Y: {:.2f} Z: {:.2f} - Cheat Flagged At: {}",
                reportName, playerName, player->GetGUID().ToString(), counter, totalReports, clientSpeedRate, speedRate, extraInfo, latency, player->GetSession()->GetRemoteAddress().c_str(), xDiff, yDiff, zDiff, goXYZ);
            DoToAllGMs([&](Player* p)
                {
                    ChatHandler chat(p->GetSession());
                    chat.PSendSysMessage("{} 命中反外挂类型 {} 第{}次(累计{}) 延迟: {}ms 距离xyz: {:.2f},{:.2f},{:.2f} 服务端限速 {:.2f} 玩家速度 {:.2f}{}", chat.playerLink(playerName), reportName, counter, totalReports, latency, xDiff, yDiff, zDiff, speedRate, clientSpeedRate, extraInfo);
                });
        }
        else
        {
            LOG_INFO("anticheat.module", "AnticheatMgr:: {} detected player {} ({}) #{} (total: {}) - Measured {:.2f} vs Allowed {:.2f}{} - Latency: {} ms - IP: {} - Cheat Flagged At: {}",
                reportName, playerName, player->GetGUID().ToString(), counter, totalReports, clientSpeedRate, speedRate, extraInfo, latency, player->GetSession()->GetRemoteAddress().c_str(), goXYZ);
            DoToAllGMs([&](Player* p)
                {
                    ChatHandler chat(p->GetSession());
                    chat.PSendSysMessage("{} 命中反外挂类型 {} 第{}次(累计{}) 延迟: {}ms 服务端限速 {:.2f} 玩家速度 {:.2f}{}", chat.playerLink(playerName), reportName, counter, totalReports, latency, speedRate, clientSpeedRate, extraInfo);
                });
        }
    }
}

uint32 AnticheatMgr::GetTeleportSkillCooldownDurationInMS(Player* player) const
{
    switch (player->getClass())
    {
        case CLASS_ROGUE:
            if (player->HasAura(FILTHY_TRICKS_RANK_2))
                return 20000u;
            else if (player->HasAura(FILTHY_TRICKS_RANK_1))
                return 25000u;
            return 30000u;
        case CLASS_MAGE:
            if (player->HasAura(BLINK_COOLDOWN_REDUCTION)) // Bonus from Vanilla/Early TBC pvp gear.
                return 13000u;
            return 15000u;
        default:
            return 0u;
    }
}

float AnticheatMgr::GetTeleportSkillDistanceInYards(Player* player) const
{
    switch (player->getClass())
    {
        case CLASS_ROGUE: // The rogue's teleport spell is Shadowstep.
            return 25.0f; // Synful-Syn: Help needed! At least, 25 yards adjustment is better than nothing!
            // The spell can be casted at a maximum of 25 yards from the middle of the ennemy and teleports the player a short distance behind the target which might be over 25 yards, especially when the target is facing the rogue.
            // Using Shadowstep on Onyxia at as far as I could moved me by 44 yards. Doing it on a blood elf in duel moved me 29 yards.
        case CLASS_MAGE: // The mage's teleport spell is Blink.
            if (player->HasAura(GLYPH_OF_BLINK))
                return 25.1f; // Includes a 0.1 miscalculation margin.
            return 20.1f; // Includes a 0.1 miscalculation margin.
        default:
            return 0.0f;
    }
}

namespace
{
    inline bool IsGraceActive(uint32 nowMs, uint32 untilMs)
    {
        return untilMs != 0 && static_cast<int32>(untilMs - nowMs) > 0;
    }

    inline uint32 ComputeSpeedGraceMs(uint32 latencyMs)
    {
        uint32 clamped = std::min<uint32>(latencyMs, 2000u);
        return std::max<uint32>(1500u, clamped * 2u + 500u);
    }

    inline void ExtendSpeedGrace(AnticheatData& data, float rate, uint32 nowMs, uint32 durationMs)
    {
        data.speedGraceRate = IsGraceActive(nowMs, data.speedGraceUntil) ? std::max(data.speedGraceRate, rate) : rate;
        uint32 newUntil = nowMs + durationMs;
        if (!IsGraceActive(nowMs, data.speedGraceUntil) || static_cast<int32>(newUntil - data.speedGraceUntil) > 0)
            data.speedGraceUntil = newUntil;
    }

    inline UnitMoveType ResolveMoveTypeFromFlags(uint32 flags)
    {
        // Derive mode from incoming packet flags (player->m_movementInfo is still previous frame in OnPlayerMove).
        if (flags & MOVEMENTFLAG_FLYING)
            return MOVE_FLIGHT;
        if (flags & MOVEMENTFLAG_SWIMMING)
            return MOVE_SWIM;
        if (flags & MOVEMENTFLAG_WALKING)
            return MOVE_WALK;
        return MOVE_RUN;
    }

    inline bool IsSpeedAckForType(uint32 opcode, UnitMoveType moveType)
    {
        switch (moveType)
        {
            case MOVE_WALK:   return opcode == CMSG_FORCE_WALK_SPEED_CHANGE_ACK;
            case MOVE_RUN:    return opcode == CMSG_FORCE_RUN_SPEED_CHANGE_ACK;
            case MOVE_SWIM:   return opcode == CMSG_FORCE_SWIM_SPEED_CHANGE_ACK;
            case MOVE_FLIGHT: return opcode == CMSG_FORCE_FLIGHT_SPEED_CHANGE_ACK;
            default:          return false;
        }
    }

    inline const char* GetMoveTypeName(UnitMoveType moveType)
    {
        switch (moveType)
        {
            case MOVE_WALK:   return "WALK";
            case MOVE_RUN:    return "RUN";
            case MOVE_SWIM:   return "SWIM";
            case MOVE_FLIGHT: return "FLIGHT";
            default:          return "OTHER";
        }
    }
}

bool AnticheatMgr::IsOnValidTransport(Player* player, MovementInfo const& movementInfo) const
{
    if (player->GetTransport())
        return true;

    if (!movementInfo.HasMovementFlag(MOVEMENTFLAG_ONTRANSPORT) || movementInfo.transport.guid.IsEmpty())
        return false;

    Map* map = player->GetMap();
    if (!map)
        return false;

    if (map->GetTransport(movementInfo.transport.guid))
        return true;

    if (GameObject* go = map->GetGameObject(movementInfo.transport.guid))
        return go->GetGoType() == GAMEOBJECT_TYPE_TRANSPORT;

    return false;
}

void AnticheatMgr::SpeedHackDetection(Player* player, AnticheatData& data, MovementInfo const& movementInfo, uint32 opcode, bool canTeleport, uint32 nowMs)
{
    if (!m_detectSpeedHack)
        return;

    uint32 const mapId = player->GetMapId();

    // First sample, map change, server teleport, or exempt transport/elevator: reset baseline only.
    if (canTeleport || !data.hasSpeedBase || data.speedBaseMapId != mapId ||
        IsGraceActive(nowMs, data.externalSpeedGraceUntil) ||
        IsOnValidTransport(player, movementInfo) ||
        IsOnValidTransport(player, data.GetLastMovementInfo()))
    {
        data.ResetSpeedBase();
        data.SetSpeedBase(movementInfo.pos, movementInfo.time, mapId);
        return;
    }

    for (uint32 spellId : m_exemptSpeedAuraIds)
    {
        if (player->HasAura(spellId))
        {
            data.ResetSpeedBase();
            data.SetSpeedBase(movementInfo.pos, movementInfo.time, mapId);
            return;
        }
    }

    UnitMoveType const moveType = ResolveMoveTypeFromFlags(movementInfo.flags);
    float const currentSpeed = player->GetSpeed(moveType);
    uint32 const latencyMs = player->GetSession()->GetLatency();

    // Latch old higher speed on downgrade (dismount/snare) or mode switch (flight->run, run->swim).
    if (moveType == data.lastSpeedMoveType)
    {
        if (currentSpeed + 0.05f < data.lastSpeedModeRate)
            ExtendSpeedGrace(data, data.lastSpeedModeRate, nowMs, ComputeSpeedGraceMs(latencyMs));
    }
    else if (data.lastSpeedModeRate > currentSpeed + 0.05f)
    {
        ExtendSpeedGrace(data, data.lastSpeedModeRate, nowMs, 500u);
    }

    float allowedSpeed = currentSpeed;
    if (IsGraceActive(nowMs, data.speedGraceUntil))
        allowedSpeed = std::max(allowedSpeed, data.speedGraceRate);
    else
        data.speedGraceRate = 0.0f;

    bool const isFalling = movementInfo.HasMovementFlag(MOVEMENTFLAG_FALLING | MOVEMENTFLAG_FALLING_FAR);
    bool const isJump = (opcode == MSG_MOVE_JUMP);
    bool const isFallLand = (opcode == MSG_MOVE_FALL_LAND);

    // Track airborne horizontal inertia (e.g. jump on 100% mount at 14 yd/s, dismount mid-air to 7 yd/s).
    if (moveType == MOVE_FLIGHT || moveType == MOVE_SWIM)
    {
        data.isAirborne = false;
        data.airborneSpeedRate = 0.0f;
    }
    else if (isJump || (isFalling && !data.isAirborne))
    {
        data.isAirborne = true;
        data.airborneSpeedRate = std::max(data.airborneSpeedRate, allowedSpeed);
    }

    if (data.isAirborne && (isFalling || isFallLand))
        allowedSpeed = std::max(allowedSpeed, data.airborneSpeedRate);

    auto finalizeFrame = [&]()
    {
        // Reuse AZ's m_forced_speed_changes counter: once the last pending speed ACK arrives, close grace quickly.
        if (IsSpeedAckForType(opcode, moveType) && player->m_forced_speed_changes[moveType] <= 1 && IsGraceActive(nowMs, data.speedGraceUntil))
        {
            uint32 const tailUntil = nowMs + 250u;
            if (static_cast<int32>(data.speedGraceUntil - tailUntil) > 0)
                data.speedGraceUntil = tailUntil;
        }

        if (isFallLand || (!isFalling && !isJump))
        {
            if (data.isAirborne && data.airborneSpeedRate > currentSpeed + 0.05f)
                ExtendSpeedGrace(data, data.airborneSpeedRate, nowMs, 350u);
            data.isAirborne = false;
            data.airborneSpeedRate = 0.0f;
        }

        data.lastSpeedMoveType = static_cast<uint8>(moveType);
        data.lastSpeedModeRate = currentSpeed;
    };

    int32 const signedTimeDiff = static_cast<int32>(movementInfo.time - data.speedBaseTime);
    if (signedTimeDiff < 0)
    {
        data.SetSpeedBase(movementInfo.pos, movementInfo.time, mapId);
        finalizeFrame();
        return;
    }

    uint32 const timeDiff = static_cast<uint32>(signedTimeDiff);
    bool const use3D = (moveType == MOVE_FLIGHT || moveType == MOVE_SWIM);
    float const distSq = use3D ? movementInfo.pos.GetExactDistSq(data.speedBasePos) : movementInfo.pos.GetExactDist2dSq(data.speedBasePos);

    // Zero-move fast path (no sqrt): do NOT advance baseline time mid-run, preventing timeDiff halving (7 -> 14 yd/s).
    if (distSq < 0.0001f)
    {
        bool const isMoving = movementInfo.HasMovementFlag(MOVEMENTFLAG_MASK_MOVING);
        bool const isStartMove = (opcode == MSG_MOVE_START_FORWARD || opcode == MSG_MOVE_START_BACKWARD ||
                                  opcode == MSG_MOVE_START_STRAFE_LEFT || opcode == MSG_MOVE_START_STRAFE_RIGHT ||
                                  opcode == MSG_MOVE_START_ASCEND || opcode == MSG_MOVE_START_DESCEND);
        if (!isMoving || isStartMove)
        {
            data.SetSpeedBase(movementInfo.pos, movementInfo.time, mapId);
            if (data.overspeedDebt > 0.0f && timeDiff > 0)
                data.overspeedDebt = std::max(0.0f, data.overspeedDebt - 1.5f * (static_cast<float>(timeDiff) * 0.001f));
        }
        finalizeFrame();
        return;
    }

    // Merge ultra-short packets (<200ms and <12 yd) to avoid high-FPS jitter spikes (no sqrt).
    if (timeDiff == 0 || (timeDiff < 200u && distSq < 144.0f))
    {
        finalizeFrame();
        return;
    }

    float const dist = std::sqrt(distSq);
    float const dtSec = static_cast<float>(timeDiff) * 0.001f;
    float const clientSpeedRate = dist / dtSec;

    data.SetSpeedBase(movementInfo.pos, movementInfo.time, mapId);

    float const maxAllowedDist = allowedSpeed * m_speedAllowedMultiplier * dtSec;
    float const excess = dist - maxAllowedDist;

    if (excess > 0.0f)
        data.overspeedDebt = std::min(4.0f, data.overspeedDebt + excess);
    else if (data.overspeedDebt > 0.0f)
        data.overspeedDebt = std::max(0.0f, data.overspeedDebt - 1.5f * dtSec);

    if (excess > 0.0f && data.overspeedDebt >= 2.0f)
    {
        std::string extraInfo = Acore::StringFormat(" [{}:{}ms 距:{:.2f} 债:{:.2f} f:0x{:X} op:0x{:X}]",
            GetMoveTypeName(moveType), timeDiff, dist, data.overspeedDebt, movementInfo.flags, opcode);
        BuildReport(player, SPEED_HACK_REPORT, movementInfo, allowedSpeed, clientSpeedRate, extraInfo, &data);
    }

    finalizeFrame();
}

void AnticheatMgr::FlyHackDetection(Player* player, MovementInfo const& movementInfo, AnticheatData& data)
{
    if (!m_detectFlyHack)
    {
        return;
    }

    // 光环例外检查
    for (uint32 spellId : m_exemptFlyAuraIds)
    {
        if (player->HasAura(spellId))
            return;
    }

    if (player->HasAuraType(SPELL_AURA_FLY) || player->HasAuraType(SPELL_AURA_MOD_INCREASE_MOUNTED_FLIGHT_SPEED) || player->HasAuraType(SPELL_AURA_MOD_FLIGHT_SPEED_ALWAYS))//overkill but wth
    {
        return;
    }

    /*Thanks to @LilleCarl for info to check extra flag*/
    bool stricterChecks = true;
    if (m_stricterFlyHackCheck)
    {
        stricterChecks = !(movementInfo.HasMovementFlag(MOVEMENTFLAG_ASCENDING | MOVEMENTFLAG_DESCENDING) && !player->IsInWater());
    }

    if (!movementInfo.HasMovementFlag(MOVEMENTFLAG_CAN_FLY) && !movementInfo.HasMovementFlag(MOVEMENTFLAG_FLYING) && stricterChecks)
    {
        return;
    }

    BuildReport(player, FLY_HACK_REPORT, movementInfo, 0.0f, 0.0f, "", &data);
}

void AnticheatMgr::JumpHackDetection(Player* player, MovementInfo const& movementInfo, uint32 opcode, AnticheatData& data, bool moved2d)
{
    if (!m_detectJumpHack)
        return;

    if (data.GetLastOpcode() == MSG_MOVE_JUMP && opcode == MSG_MOVE_JUMP)
    {
        BuildReport(player, JUMP_HACK_REPORT, movementInfo, 0.0f, 0.0f, "", &data);
        return;
    }

    // Cheap guards first so disabled stricter check / ground movement skip GetMapHeight and GetWaterLevel completely.
    if (!m_stricterDetectJumpHack || !moved2d)
        return;

    // We exempt select areas found in 335 to prevent false hack hits
    if (player->GetAreaId() == 4273) //Celestial Planetarium Observer Battle has a narrow path that false flags
        return;

    if (data.GetLastOpcode() == MSG_MOVE_JUMP && !player->IsFalling())
        return;

    if (!player->HasUnitMovementFlag(MOVEMENTFLAG_DISABLE_GRAVITY) && movementInfo.jump.zspeed < -10.0f)
        return;

    if ((movementInfo.flags & (MOVEMENTFLAG_CAN_FLY | MOVEMENTFLAG_FLYING)) != 0)
        return;

    if (player->IsInWater() || movementInfo.pos.GetPositionZ() < player->GetPositionZ())
        return;

    if (player->HasAuraType(SPELL_AURA_FLY) || player->HasAuraType(SPELL_AURA_MOD_INCREASE_FLIGHT_SPEED)
        || player->HasAuraType(SPELL_AURA_MOD_INCREASE_MOUNTED_FLIGHT_SPEED) || player->HasAuraType(SPELL_AURA_MOD_FLIGHT_SPEED_ALWAYS)
        || player->HasAuraType(SPELL_AURA_MOD_MOUNTED_FLIGHT_SPEED_ALWAYS)
        || player->HasAuraType(SPELL_AURA_WATER_WALK) || player->HasAuraType(SPELL_AURA_FEATHER_FALL)
        || player->HasAuraType(SPELL_AURA_SAFE_FALL))
    {
        return;
    }

    if (movementInfo.pos.GetPositionZ() - 7.0f < player->GetMap()->GetWaterLevel(movementInfo.pos.GetPositionX(), movementInfo.pos.GetPositionY()))
        return;

    float const ground_Z = movementInfo.pos.GetPositionZ() - player->GetMapHeight(movementInfo.pos.GetPositionX(), movementInfo.pos.GetPositionY(), movementInfo.pos.GetPositionZ());
    if (ground_Z > 5.0f)
        BuildReport(player, JUMP_HACK_REPORT, movementInfo, 0.0f, 0.0f, "", &data);
}

void AnticheatMgr::TeleportPlaneHackDetection(Player* player, MovementInfo const& movementInfo, uint32 opcode, AnticheatData& data, uint8 liquidStatus, bool moved2d)
{
    if (!m_detectTelePlaneHack)
        return;

    // We exempt select areas found in 335 to prevent false hack hits
    if (player->GetAreaId() == 4273) //Celestial Planetarium Observer Battle has a narrow path that false flags
        return;

    if (player->HasAuraType(SPELL_AURA_WATER_WALK))
        return;

    if (player->HasAuraType(SPELL_AURA_WATER_BREATHING))
        return;

    if (player->HasAuraType(SPELL_AURA_GHOST))
        return;

    // We don't need to check for a water walking hack if the player hasn't moved
    // This is necessary since MovementHandler fires if you rotate the camera in place
    if (!moved2d)
        return;

    if (data.GetLastOpcode() == MSG_MOVE_JUMP)
        return;

    if (opcode == MSG_MOVE_FALL_LAND)
        return;

    if (liquidStatus == LIQUID_MAP_ABOVE_WATER)
        return;

    if (movementInfo.HasMovementFlag(MOVEMENTFLAG_FALLING | MOVEMENTFLAG_SWIMMING))
        return;

    // If he is flying we dont need to check
    if (movementInfo.HasMovementFlag(MOVEMENTFLAG_CAN_FLY | MOVEMENTFLAG_FLYING))
        return;

    // 光环例外检查
    for (uint32 spellId : m_exemptTeleportAuraIds)
    {
        if (player->HasAura(spellId))
            return;
    }

    float pos_z = player->GetPositionZ();
    float ground_Z = player->GetFloorZ();
    float groundZ = player->GetMapHeight(player->GetPositionX(), player->GetPositionY(), MAX_HEIGHT);
    float floorZ = player->GetMapHeight(player->GetPositionX(), player->GetPositionY(), player->GetPositionZ());

    // More than 2 yd above or below ground.
    if (groundZ == floorZ && fabs(ground_Z - pos_z) > 2.0f)
    {
        BuildReport(player, TELEPORT_PLANE_HACK_REPORT, movementInfo, 0.0f, 0.0f, "", &data);
    }
}

void AnticheatMgr::ClimbHackDetection(Player* player, MovementInfo const& movementInfo, uint32 opcode, AnticheatData& data)
{
    if (!m_detectClimbHack)
        return;

    // in this case we don't care if they are "legal" flags, they are handled in another parts of the Anticheat Manager.
    if (player->IsInWater() ||
        player->IsFlying() ||
        player->IsFalling())
        return;

    // If the player jumped, we dont want to check for climb hack
    // This can lead to false positives for climbing game objects legit
    if (opcode == MSG_MOVE_JUMP)
        return;

    if (player->HasUnitMovementFlag(MOVEMENTFLAG_FALLING | MOVEMENTFLAG_CAN_FLY | MOVEMENTFLAG_FLYING | MOVEMENTFLAG_SWIMMING))
        return;

    Position const playerPos = player->GetPosition();
    float const diffz = movementInfo.pos.GetPositionZ() - playerPos.GetPositionZ();
    if (diffz <= 1.87f)
        return;

    float const tanangle = movementInfo.pos.GetExactDist2d(&playerPos) / diffz;
    if (tanangle < 0.57735026919f) // 30 degrees
        BuildReport(player, CLIMB_HACK_REPORT, movementInfo, 0.0f, 0.0f, "", &data);
}

void AnticheatMgr::TeleportHackDetection(Player* player, MovementInfo const& movementInfo, AnticheatData& data, uint32 nowMs)
{
    if (!m_detectTelePortHack)
        return;

    if (data.GetLastOpcode() == MSG_DELAY_GHOST_TELEPORT)
        return;

    MovementInfo const& lastMi = data.GetLastMovementInfo();
    float const lastX = lastMi.pos.GetPositionX();
    float const newX = movementInfo.pos.GetPositionX();

    float const lastY = lastMi.pos.GetPositionY();
    float const newY = movementInfo.pos.GetPositionY();

    float const lastZ = lastMi.pos.GetPositionZ();
    float const newZ = movementInfo.pos.GetPositionZ();

    float const xDiff = fabs(lastX - newX);
    float const yDiff = fabs(lastY - newY);
    float const zDiff = fabs(lastZ - newZ);

    if (xDiff < 50.0f && yDiff < 50.0f)
    {
        if (player->CanTeleport())
            player->SetCanTeleport(false);
        return;
    }

    if (player->IsFalling())
        return;

    // 光环例外检查
    for (uint32 spellId : m_exemptTeleportAuraIds)
    {
        if (player->HasAura(spellId))
            return;
    }

    if (IsOnValidTransport(player, movementInfo) || IsOnValidTransport(player, lastMi))
        return;

    if (player->CanTeleport())
    {
        player->SetCanTeleport(false);
        return;
    }

    if (player->IsBeingTeleported())
        return;

    // Allow bounded packet-loss recovery only if player was already moving, both client & server clocks elapsed,
    // effective window <= 3.5s (on-foot max ~30 yd < 50 yd), distance fits real speed, and cooldown >= 10s
    // (defeats instant teleports, fake client timestamps, standing-then-teleport, and repeated lag-switch bursts).
    if (lastMi.HasMovementFlag(MOVEMENTFLAG_MASK_MOVING) && lastMi.time != 0 && data.lastMoveServerTimeMs != 0)
    {
        int32 const clientDt = static_cast<int32>(movementInfo.time - lastMi.time);
        int32 const serverDt = static_cast<int32>(nowMs - data.lastMoveServerTimeMs);
        bool const cooldownReady = (data.lastTeleportLagExemptMs == 0 || static_cast<int32>(nowMs - data.lastTeleportLagExemptMs) >= 10000);
        if (cooldownReady && clientDt > 0 && serverDt > 0)
        {
            uint32 const effectiveDtMs = std::min<uint32>(std::min<uint32>(clientDt, serverDt), 3500u);
            float const dtSec = static_cast<float>(effectiveDtMs) * 0.001f;
            float allowedSpeed = player->GetSpeed(ResolveMoveTypeFromFlags(movementInfo.flags));
            if (IsGraceActive(nowMs, data.speedGraceUntil))
                allowedSpeed = std::max(allowedSpeed, data.speedGraceRate);
            if (data.isAirborne)
                allowedSpeed = std::max(allowedSpeed, data.airborneSpeedRate);
            float const maxReach = allowedSpeed * m_speedAllowedMultiplier * dtSec + 4.0f;
            if ((xDiff * xDiff + yDiff * yDiff) <= maxReach * maxReach)
            {
                data.lastTeleportLagExemptMs = nowMs;
                return;
            }
        }
    }

    if (player->duel)
    {
        Player* opponent = player->duel->Opponent;

        SendMiddleScreenGMMessage("|cFFFFFC00[决斗告警 |cFF60FF00" + player->GetName() + "|cFF00FFFF] 决斗中疑似瞬移外挂！对手: [|cFF60FF00" + opponent->GetName() + "|cFF00FFFF]");

        uint32 latency = player->GetSession()->GetLatency();
        std::string goXYZ = ".go xyz " + std::to_string(player->GetPositionX()) + " " + std::to_string(player->GetPositionY()) + " " + std::to_string(player->GetPositionZ() + 1.0f) + " " + std::to_string(player->GetMapId()) + " " + std::to_string(player->GetOrientation());
        std::string goXYZ2 = ".go xyz " + std::to_string(opponent->GetPositionX()) + " " + std::to_string(opponent->GetPositionY()) + " " + std::to_string(opponent->GetPositionZ() + 1.0f) + " " + std::to_string(opponent->GetMapId()) + " " + std::to_string(opponent->GetOrientation());
        uint32 latency2 = opponent->GetSession()->GetLatency();
        DoToAllGMs([&](Player* p)
            {
                ChatHandler chat(p->GetSession());
                chat.PSendSysMessage("{} 决斗中疑似瞬移外挂 (延迟: {}ms)，对手 {} (延迟: {}ms)", chat.playerLink(player->GetName()), latency, chat.playerLink(opponent->GetName()), latency2);
            });

        LOG_INFO("anticheat.module", "AnticheatMgr:: DUEL ALERT Teleport-Hack detected player {} ({}) while dueling {} - Latency: {} ms - IP: {} - GPS Diff X: {} Y: {} Z: {} - Cheat Flagged At: {}", player->GetName(), player->GetGUID().ToString(), opponent->GetName(), latency, player->GetSession()->GetRemoteAddress().c_str(), xDiff, yDiff, zDiff, goXYZ);
        LOG_INFO("anticheat.module", "AnticheatMgr:: DUEL ALERT Teleport-Hack detected player {} ({}) while dueling {} - Latency: {} ms - IP: {} - GPS Diff X: {} Y: {} Z: {} - Cheat Flagged At: {}", opponent->GetName(), opponent->GetGUID().ToString(), player->GetName(), latency2, opponent->GetSession()->GetRemoteAddress().c_str(), xDiff, yDiff, zDiff, goXYZ2);
        BuildReport(player, TELEPORT_HACK_REPORT, movementInfo, 0.0f, 0.0f, "", &data);
        BuildReport(opponent, TELEPORT_HACK_REPORT, movementInfo);
    }

    BuildReport(player, TELEPORT_HACK_REPORT, movementInfo, 0.0f, 0.0f, "", &data);
}

void AnticheatMgr::IgnoreControlHackDetection(Player* player, MovementInfo const& movementInfo, uint32 opcode, AnticheatData& data, bool canTeleport, uint32 nowMs)
{
    if (!m_ignoreControlHack)
        return;

    if (!player->HasAuraType(SPELL_AURA_MOD_ROOT) || player->GetVehicle() || canTeleport || player->IsBeingTeleported())
    {
        data.hasRootAnchor = false;
        return;
    }

    if (data.GetLastOpcode() == MSG_MOVE_JUMP || opcode == MSG_MOVE_FALL_LAND)
        return;

    if (movementInfo.HasMovementFlag(MOVEMENTFLAG_FALLING | MOVEMENTFLAG_SWIMMING))
        return;

    // Bounded post-root grace (0.5-2.0s from AnticheatSetRootACKUpd) absorbs in-flight packets without letting spoofed high latency disable detection forever.
    if (IsGraceActive(nowMs, data.rootGraceUntil))
        return;

    // Latch anchor on the first post-grace packet so micro-stepping (e.g. 0.4 yd/packet) still accumulates past 0.5 yd.
    if (!data.hasRootAnchor)
    {
        data.rootAnchorPos = movementInfo.pos;
        data.hasRootAnchor = true;
        return;
    }

    float const dx = movementInfo.pos.GetPositionX() - data.rootAnchorPos.GetPositionX();
    float const dy = movementInfo.pos.GetPositionY() - data.rootAnchorPos.GetPositionY();
    if (dx * dx + dy * dy > 0.25f) // Ignore <0.5 yd rounding/jitter; MustCheckTempReports filters stray 1-2 stale packets.
        BuildReport(player, IGNORE_CONTROL_REPORT, movementInfo, 0.0f, 0.0f, "", &data);
}

void AnticheatMgr::GravityHackDetection(Player* player, MovementInfo const& movementInfo, AnticheatData& data)
{
    if (!m_detectGravityHack)
        return;

    if (player->HasAuraType(SPELL_AURA_FEATHER_FALL))
        return;

    if (data.GetLastOpcode() == MSG_MOVE_JUMP)
    {
        if (!player->HasUnitMovementFlag(MOVEMENTFLAG_DISABLE_GRAVITY) && movementInfo.jump.zspeed < -10.0f)
        {
            BuildReport(player, GRAVITY_HACK_REPORT, movementInfo, 0.0f, 0.0f, "", &data);
        }
    }
}

void AnticheatMgr::WalkOnWaterHackDetection(Player* player, MovementInfo const& movementInfo, AnticheatData& data, uint8 liquidStatus, bool moved2d)
{
    if (!m_detectWaterWalkHack)
        return;

    // We don't need to check for a water walking hack if the player hasn't moved
    // This is necessary since MovementHandler fires if you rotate the camera in place
    if (!moved2d)
        return;

    if (liquidStatus == LIQUID_MAP_WATER_WALK && !player->IsFlying())
    {
        if (!data.GetLastMovementInfo().HasMovementFlag(MOVEMENTFLAG_WATERWALKING) && !movementInfo.HasMovementFlag(MOVEMENTFLAG_WATERWALKING))
        {
            BuildReport(player, WALK_WATER_HACK_REPORT, movementInfo, 0.0f, 0.0f, "", &data);
        }
    }

    // ghost can water walk
    if (player->HasAuraType(SPELL_AURA_GHOST))
        return;

    // Prevents the False Positive for water walking when you ressurrect.
    if (data.GetLastOpcode() == MSG_DELAY_GHOST_TELEPORT)
        return;

    if (data.GetLastMovementInfo().HasMovementFlag(MOVEMENTFLAG_WATERWALKING) && movementInfo.HasMovementFlag(MOVEMENTFLAG_WATERWALKING))
    {
        if (player->HasAuraType(SPELL_AURA_WATER_WALK) || player->HasAuraType(SPELL_AURA_FEATHER_FALL) ||
            player->HasAuraType(SPELL_AURA_SAFE_FALL))
        {
            return;
        }
    }
    else if (!data.GetLastMovementInfo().HasMovementFlag(MOVEMENTFLAG_WATERWALKING) && !movementInfo.HasMovementFlag(MOVEMENTFLAG_WATERWALKING))
    {
        return;
    }

    BuildReport(player, WALK_WATER_HACK_REPORT, movementInfo, 0.0f, 0.0f, "", &data);
}

void AnticheatMgr::ZAxisHackDetection(Player* player, MovementInfo const& movementInfo, AnticheatData& data, uint8 liquidStatus, bool moved2d)
{
    if (!m_detectZaxisHack)
        return;

    // If he is flying we dont need to check
    if (movementInfo.HasMovementFlag(MOVEMENTFLAG_CAN_FLY))
        return;

    if (movementInfo.HasMovementFlag(MOVEMENTFLAG_FLYING))
        return;

    // If the player is allowed to waterwalk (or he is dead because he automatically waterwalks then) we dont need to check any further
    // We also stop if the player is in water, because otherwise you get a false positive for swimming
    if (movementInfo.HasMovementFlag(MOVEMENTFLAG_WATERWALKING) || player->IsInWater() || !player->IsAlive())
        return;

    // We exempt select areas found in 335 to prevent false hack hits
    switch (player->GetAreaId())
    {
        case 10:    // Duskwood bridge
        case 40:    // Westfall bridge
        case 321:   // Hammerfall wooden balcony
        case 495:   // Ring of Judgement just being in the area false flags
        case 721:   // Gnomeregan, some corridor inside the instance, .go xyz -466.640076 260.263092 -208.009796
        case 796:   // Scarlet Monastery, armory, .go xyz 1744.680786 -364.786957 8.011654
        case 3789:  // Shadow Labyrinth, boxes inside the instance, .go xyz -409.122559 -120.865135 15.713029
        case 3847:  // Botanica, Laj's platform, .go xyz -204.576462 391.573334 -11.178043
        case 4161:  // Wymrest Temple just being in the area false flags
        case 4273:  // Celestial Planetarium Observer Battle has a narrow path that false flags
            return;
        default:
            break;
    }

    // We want to exclude this LiquidStatus from detection because it leads to false positives on boats, docks etc.
    // Basically everytime you stand on a game object in water
    if (liquidStatus == LIQUID_MAP_ABOVE_WATER)
        return;

    // We don't need to check for a ignore z if the player hasn't moved
    // This is necessary since MovementHandler fires if you rotate the camera in place
    if (!moved2d)
        return;

    // This is Black Magic. Check only for x and y difference but no z difference that is greater then or equal to z +2.5 of the ground
    if (data.GetLastMovementInfo().pos.GetPositionZ() == movementInfo.pos.GetPositionZ()
        && player->GetPositionZ() >= player->GetFloorZ() + 2.5f)
    {
        BuildReport(player, ZAXIS_HACK_REPORT, movementInfo, 0.0f, 0.0f, "", &data);
    }
}

// basic detection
void AnticheatMgr::AntiSwimHackDetection(Player* player, MovementInfo const& movementInfo, uint32 opcode, AnticheatData& data, uint8 liquidStatus)
{
    if (!m_antiSwimHack)
        return;

    if (player->GetAreaId() == 2100) //Maraudon https://github.com/azerothcore/azerothcore-wotlk/issues/2437
        return;

    if (opcode == MSG_MOVE_JUMP)
        return;

    if (movementInfo.HasMovementFlag(MOVEMENTFLAG_FALLING | MOVEMENTFLAG_SWIMMING))
        return;

    if (liquidStatus == LIQUID_MAP_UNDER_WATER)
    {
        BuildReport(player, ANTISWIM_HACK_REPORT, movementInfo, 0.0f, 0.0f, "", &data);
    }
}

// basic detection
void AnticheatMgr::AntiKnockBackHackDetection(Player* player, MovementInfo const& movementInfo, AnticheatData& data)
{
    if (!m_antiKnockBack)
        return;

    //if a knockback helper is not passed then we ignore
    //if player has root state we ignore, knock back does not break root
    if (!player->CanKnockback() || player->HasUnitState(UNIT_STATE_ROOT))
        return;

    if (movementInfo.pos == data.GetLastMovementInfo().pos)
    {
        BuildReport(player, ANTIKNOCK_BACK_HACK_REPORT, movementInfo, 0.0f, 0.0f, "", &data);
    }
    else if (player->CanKnockback())
        player->SetCanKnockback(false);
}

// basic detection
void AnticheatMgr::NoFallDamageDetection(Player* player, MovementInfo const& movementInfo, AnticheatData& data, uint8 liquidStatus)
{
    if (!m_noFallDamage)
        return;

    // ghost can not get damaged
    if (player->HasAuraType(SPELL_AURA_GHOST))
        return;

    // players with water walk aura jumping on to the water from ledge would not get damage and neither will safe fall and feather fall
    if (((player->HasAuraType(SPELL_AURA_WATER_WALK) && liquidStatus == LIQUID_MAP_WATER_WALK && !player->IsFlying())) ||
        player->HasAuraType(SPELL_AURA_FEATHER_FALL) || player->HasAuraType(SPELL_AURA_SAFE_FALL))
    {
        return;
    }

    float const lastZ = data.GetLastMovementInfo().pos.GetPositionZ();
    float const newZ = movementInfo.pos.GetPositionZ();
    float const zDiff = lastZ - newZ;

    // in the Player::Handlefall 14.57f is used to calculated the damageperc formula below to 0 for fall damamge
    if (zDiff > 14.57f && (movementInfo.HasMovementFlag(MOVEMENTFLAG_FALLING) || data.GetLastMovementInfo().HasMovementFlag(MOVEMENTFLAG_FALLING)))
    {
        int32 const safe_fall = player->GetTotalAuraModifier(SPELL_AURA_SAFE_FALL);
        float const damageperc = 0.018f * (zDiff - safe_fall) - 0.2426f;
        uint32 const damage = static_cast<uint32>(damageperc * player->GetMaxHealth() * sWorld->getRate(RATE_DAMAGE_FALL));
        if (damage == 0 && !player->IsImmunedToDamageOrSchool(SPELL_SCHOOL_MASK_NORMAL))
        {
            BuildReport(player, NO_FALL_DAMAGE_HACK_REPORT, movementInfo, 0.0f, 0.0f, "", &data);
        }
    }
}

void AnticheatMgr::BGreport(Player* player, MovementInfo const& movementInfo, AnticheatData& data)
{
    uint32 const counter = data.GetTypeReports(TELEPORT_HACK_REPORT) + 1;
    uint32 const totalReports = data.GetTotalReports() + 1;
    uint32 const alertFrequency = GetAlertFrequencyConfigFromReportType(TELEPORT_HACK_REPORT);
    if ((counter - 1) % alertFrequency == 0)
    {
        SendMiddleScreenGMMessage("|cFF00FFFF[|cFF60FF00" + player->GetName() + "|cFF00FFFF] 战场开始前离开出生点！(第" + std::to_string(counter) + "次)");

        uint32 latency = player->GetSession()->GetLatency();
        std::string goXYZ = ".go xyz " + std::to_string(player->GetPositionX()) + " " + std::to_string(player->GetPositionY()) + " " + std::to_string(player->GetPositionZ() + 1.0f) + " " + std::to_string(player->GetMapId()) + " " + std::to_string(player->GetOrientation());
        LOG_INFO("anticheat.module", "AnticheatMgr:: BG Start Spot Exploit-Hack detected player {} ({}) #{} (total: {}) - Latency: {} ms - IP: {} - Cheat Flagged At: {}", player->GetName(), player->GetGUID().ToString(), counter, totalReports, latency, player->GetSession()->GetRemoteAddress().c_str(), goXYZ);
        DoToAllGMs([&](Player* p)
            {
                ChatHandler chat(p->GetSession());
                chat.PSendSysMessage("{} 命中反外挂类型 战场抢跑 第{}次(累计{}) 延迟: {}ms", chat.playerLink(player->GetName()), counter, totalReports, latency);
            });
    }

    BuildReport(player, TELEPORT_HACK_REPORT, movementInfo, 0.0f, 0.0f, "", &data);    // Synful-Syn: This needs a different report type.
}

void AnticheatMgr::BGStartExploit(Player* player, MovementInfo const& movementInfo, AnticheatData& data)
{
    if (!m_detectBGStartHack)
        return;

    // Caller (StartHackDetection) already verified player is in a battleground with STATUS_WAIT_JOIN.
    TeamId const teamId = player->GetTeamId();
    float const posX = movementInfo.pos.GetPositionX();
    float const posY = movementInfo.pos.GetPositionY();

    switch (player->GetMapId())
    {
        case 30: // Alterac Valley
        {
            if ((teamId == TEAM_ALLIANCE && (posX < 770.0f || posX > 940.31f || posY < -525.0f)) ||
                (teamId == TEAM_HORDE && (posY > -535.0f || posX > -1283.33f || posY < -716.0f)))
            {
                BGreport(player, movementInfo, data);
            }
            break;
        }
        case 489: // Warsong Gulch
        {
            // Only way to get this high is with engineering items malfunction.
            if (!(movementInfo.HasMovementFlag(MOVEMENTFLAG_FALLING_FAR) || data.GetLastOpcode() == MSG_MOVE_JUMP) && movementInfo.pos.GetPositionZ() > 380.0f)
            {
                BGreport(player, movementInfo, data);
            }
            if ((teamId == TEAM_ALLIANCE && (posX < 1490.0f || posY > 1500.0f || posY < 1450.0f)) ||
                (teamId == TEAM_HORDE && (posX > 957.0f || posY < 1416.0f || posY > 1466.0f)))
            {
                BGreport(player, movementInfo, data);
            }
            break;
        }
        case 529: // Arathi Basin
        {
            if ((teamId == TEAM_ALLIANCE && (posX < 1270.0f || posY < 1258.0f || posY > 1361.0f)) ||
                (teamId == TEAM_HORDE && (posX > 730.0f || posY > 724.8f)))
            {
                BGreport(player, movementInfo, data);
            }
            break;
        }
        case 566: // Eye of the Storm
        {
            if ((teamId == TEAM_ALLIANCE && (posX < 2512.0f || posY > 1610.0f || posY < 1584.0f)) ||
                (teamId == TEAM_HORDE && (posX > 1816.0f || posY > 1554.0f || posY < 1526.0f)))
            {
                BGreport(player, movementInfo, data);
            }
            break;
        }
        case 628: // Island Of Conquest
        {
            if ((teamId == TEAM_ALLIANCE && (posX > 412.0f || posY < -911.0f || posY > -760.0f)) ||
                (teamId == TEAM_HORDE && (posX < 1147.8f || posY < -855.0f || posY > -676.0f)))
            {
                BGreport(player, movementInfo, data);
            }
            break;
        }
        default:
            break;
    }
}

void AnticheatMgr::HandlePlayerLogin(Player* player)
{
    uint32 const guidLow = player->GetGUID().GetCounter();
    // we must delete stale session row to prevent errors in case of crash
    CharacterDatabase.Execute("DELETE FROM `players_reports_status` WHERE `guid` = {}", guidLow);

    AnticheatData& data = m_Players[player->GetGUID()];
    data.SetPosition(player->GetPositionX(), player->GetPositionY(), player->GetPositionZ(), player->GetOrientation(), player->GetMapId());
    data.ResetSpeedBase();
    data.lastSpeedMoveType = static_cast<uint8>(ResolveMoveTypeFromFlags(player->GetUnitMovementFlags()));
    data.lastSpeedModeRate = player->GetSpeed(static_cast<UnitMoveType>(data.lastSpeedMoveType));

    // Restore cumulative report counts and escalation progress (Kick count / Jailed flag) across logins and kicks.
    if (QueryResult result = CharacterDatabase.Query(
        "SELECT `average`, `total_reports`, `speed_reports`, `fly_reports`, `waterwalk_reports`, `jump_reports`, "
        "`teleportplane_reports`, `climb_reports`, `teleport_reports`, `ignorecontrol_reports`, `zaxis_reports`, "
        "`antiswim_reports`, `gravity_reports`, `antiknockback_reports`, `no_fall_damage_reports`, `op_ack_hack_reports`, "
        "`counter_measures_reports`, `creation_time` FROM `daily_players_reports` WHERE `guid` = {};", guidLow))
    {
        Field* fields = result->Fetch();
        data.SetAverage(fields[0].Get<float>());
        data.SetTotalReports(fields[1].Get<uint32>());
        for (uint8 i = 0; i < MAX_REPORT_TYPES; ++i)
            data.SetTypeReports(i, fields[2 + i].Get<uint32>());

        uint32 kickCount = 0;
        uint32 jailCount = 0;
        uint32 banCount = 0;
        UnpackEscalationState(fields[16].Get<uint64>(), kickCount, jailCount, banCount);
        data.SetKickCount(kickCount);
        data.SetJailCount(jailCount);
        data.SetBanCount(banCount);
        data.SetCreationTime(fields[17].Get<uint32>());
        data.SetDailyReportState(true);
        data.isDirty = false;

        if (HasAnyReports(data))
            SavePlayerData(player);
    }
}

void AnticheatMgr::HandlePlayerLogout(Player* player)
{
    auto it = m_Players.find(player->GetGUID());
    if (it != m_Players.end())
    {
        AnticheatData const& data = it->second;
        // Persist cumulative reports and escalation state before erasing memory (survives kicks and relogs).
        if (HasAnyReports(data))
            SavePlayerDataDaily(player);
    }

    // Delete online-session row so offline players don't show up in .anticheat global.
    CharacterDatabase.Execute("DELETE FROM `players_reports_status` WHERE `guid` = {}", player->GetGUID().GetCounter());
    m_Players.erase(player->GetGUID());
}

void AnticheatMgr::HandlePlayerSpellCast(Player* player, uint32 spellId)
{
    for (uint32 exemptId : m_exemptCastSpellIds)
    {
        if (spellId == exemptId)
        {
            AnticheatData& data = m_Players[player->GetGUID()];
            data.SetJustUsedMovementSpell(true);
            uint32 const nowMs = getMSTime();
            uint32 const latency = player->GetSession() ? player->GetSession()->GetLatency() : 0;
            data.externalSpeedGraceUntil = nowMs + ComputeSpeedGraceMs(latency);
            break;
        }
    }
}

void AnticheatMgr::HandlePlayerBeforeTeleport(Player* player)
{
    auto it = m_Players.find(player->GetGUID());
    if (it == m_Players.end())
        return;

    uint32 const latency = player->GetSession() ? player->GetSession()->GetLatency() : 0;
    it->second.ResetSpeedBase();
    it->second.lastMoveServerTimeMs = 0;
    it->second.externalSpeedGraceUntil = getMSTime() + ComputeSpeedGraceMs(latency);
}

void AnticheatMgr::HandlePlayerMapChanged(Player* player)
{
    auto it = m_Players.find(player->GetGUID());
    if (it == m_Players.end())
        return;

    it->second.ResetSpeedBase();
    it->second.lastMoveServerTimeMs = 0;
    it->second.lastSpeedMoveType = static_cast<uint8>(ResolveMoveTypeFromFlags(player->GetUnitMovementFlags()));
    it->second.lastSpeedModeRate = player->GetSpeed(static_cast<UnitMoveType>(it->second.lastSpeedMoveType));
}

void AnticheatMgr::HandlePlayerUnderAckMount(Player* player)
{
    auto it = m_Players.find(player->GetGUID());
    if (it == m_Players.end())
        return;

    AnticheatData& data = it->second;
    UnitMoveType const moveType = static_cast<UnitMoveType>(data.lastSpeedMoveType);
    float const currentSpeed = player->GetSpeed(moveType);
    if (data.lastSpeedModeRate > currentSpeed + 0.05f)
    {
        uint32 const latency = player->GetSession() ? player->GetSession()->GetLatency() : 0;
        ExtendSpeedGrace(data, data.lastSpeedModeRate, getMSTime(), ComputeSpeedGraceMs(latency));
    }
}

void AnticheatMgr::HandlePlayerRootApplied(Player* player)
{
    auto it = m_Players.find(player->GetGUID());
    if (it == m_Players.end())
        return;

    uint32 const latency = player->GetSession() ? player->GetSession()->GetLatency() : 0;
    uint32 const graceMs = std::clamp<uint32>(latency * 2u + 300u, 500u, 2000u);
    uint32 const nowMs = getMSTime();
    uint32 const newUntil = nowMs + graceMs;
    if (!IsGraceActive(nowMs, it->second.rootGraceUntil) || static_cast<int32>(newUntil - it->second.rootGraceUntil) > 0)
        it->second.rootGraceUntil = newUntil;
    it->second.hasRootAnchor = false;
}

bool AnticheatMgr::SavePlayerData(Player* player, bool onlyIfDirty)
{
    auto it = m_Players.find(player->GetGUID());
    if (it == m_Players.end())
        return false;

    AnticheatData& playerData = it->second;
    if (onlyIfDirty && !playerData.isDirty)
        return false;

    playerData.isDirty = false;
    uint64 const escalationState = PackEscalationState(playerData.GetKickCount(), playerData.GetJailCount(), playerData.GetBanCount());
    //                                                               1       2         3            4           5            6                 7                     8             9               10              11                   12           13              14               15                     16                     17                 18                         19
    CharacterDatabase.Execute("REPLACE INTO players_reports_status (guid,average,total_reports,speed_reports,fly_reports,jump_reports,waterwalk_reports,teleportplane_reports,climb_reports,teleport_reports,ignorecontrol_reports,zaxis_reports,antiswim_reports,gravity_reports,antiknockback_reports,no_fall_damage_reports,op_ack_hack_reports,counter_measures_reports,creation_time) VALUES ({},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{});", player->GetGUID().GetCounter(), playerData.GetAverage(), playerData.GetTotalReports(), playerData.GetTypeReports(SPEED_HACK_REPORT), playerData.GetTypeReports(FLY_HACK_REPORT), playerData.GetTypeReports(JUMP_HACK_REPORT), playerData.GetTypeReports(WALK_WATER_HACK_REPORT), playerData.GetTypeReports(TELEPORT_PLANE_HACK_REPORT), playerData.GetTypeReports(CLIMB_HACK_REPORT), playerData.GetTypeReports(TELEPORT_HACK_REPORT), playerData.GetTypeReports(IGNORE_CONTROL_REPORT), playerData.GetTypeReports(ZAXIS_HACK_REPORT), playerData.GetTypeReports(ANTISWIM_HACK_REPORT), playerData.GetTypeReports(GRAVITY_HACK_REPORT), playerData.GetTypeReports(ANTIKNOCK_BACK_HACK_REPORT), playerData.GetTypeReports(NO_FALL_DAMAGE_HACK_REPORT), playerData.GetTypeReports(OP_ACK_HACK_REPORT), escalationState, playerData.GetCreationTime());

    if (HasAnyReports(playerData))
        SavePlayerDataDaily(player);
    return true;
}

void AnticheatMgr::SavePlayerDataDaily(Player* player)
{
    AnticheatData const& playerData = m_Players[player->GetGUID()];
    uint64 const escalationState = PackEscalationState(playerData.GetKickCount(), playerData.GetJailCount(), playerData.GetBanCount());
    // Reuse existing counter_measures_reports column (no DB schema change) to persist Kick/Jail/Ban counts across relogs/restarts.
    //                                                               1       2         3            4           5            6                 7                     8             9               10              11                   12           13              14               15                     16                     17                 18                         19
    CharacterDatabase.Execute("REPLACE INTO daily_players_reports (guid,average,total_reports,speed_reports,fly_reports,jump_reports,waterwalk_reports,teleportplane_reports,climb_reports,teleport_reports,ignorecontrol_reports,zaxis_reports,antiswim_reports,gravity_reports,antiknockback_reports,no_fall_damage_reports,op_ack_hack_reports,counter_measures_reports,creation_time) VALUES ({},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{});", player->GetGUID().GetCounter(), playerData.GetAverage(), playerData.GetTotalReports(), playerData.GetTypeReports(SPEED_HACK_REPORT), playerData.GetTypeReports(FLY_HACK_REPORT), playerData.GetTypeReports(JUMP_HACK_REPORT), playerData.GetTypeReports(WALK_WATER_HACK_REPORT), playerData.GetTypeReports(TELEPORT_PLANE_HACK_REPORT), playerData.GetTypeReports(CLIMB_HACK_REPORT), playerData.GetTypeReports(TELEPORT_HACK_REPORT), playerData.GetTypeReports(IGNORE_CONTROL_REPORT), playerData.GetTypeReports(ZAXIS_HACK_REPORT), playerData.GetTypeReports(ANTISWIM_HACK_REPORT), playerData.GetTypeReports(GRAVITY_HACK_REPORT), playerData.GetTypeReports(ANTIKNOCK_BACK_HACK_REPORT), playerData.GetTypeReports(NO_FALL_DAMAGE_HACK_REPORT), playerData.GetTypeReports(OP_ACK_HACK_REPORT), escalationState, playerData.GetCreationTime());
}
uint32 AnticheatMgr::GetTotalReports(ObjectGuid guid)
{
    auto it = m_Players.find(guid);
    return it != m_Players.end() ? it->second.GetTotalReports() : 0;
}

float AnticheatMgr::GetAverage(ObjectGuid guid)
{
    auto it = m_Players.find(guid);
    return it != m_Players.end() ? it->second.GetAverage() : 0.0f;
}

uint32 AnticheatMgr::GetTypeReports(ObjectGuid guid, ReportTypes type)
{
    auto it = m_Players.find(guid);
    return it != m_Players.end() ? it->second.GetTypeReports(type) : 0;
}

bool AnticheatMgr::MustCheckTempReports(ReportTypes type)
{
    //Return false if type is any of them.
    return type != JUMP_HACK_REPORT
        && type != TELEPORT_HACK_REPORT
        && type != GRAVITY_HACK_REPORT
        && type != ANTIKNOCK_BACK_HACK_REPORT
        && type != NO_FALL_DAMAGE_HACK_REPORT;
}

void AnticheatMgr::BuildReport(Player* player, ReportTypes reportType, Optional<MovementInfo> const& optMovementInfo, float speedRate, float clientSpeedRate, std::string const& extraInfo, AnticheatData* dataPtr)
{
    OnReport(player, reportType);
    AnticheatData& data = dataPtr ? *dataPtr : m_Players[player->GetGUID()];

    if (MustCheckTempReports(reportType))
    {
        uint32 actualTime = getMSTime();

        if (!data.GetTempReportsTimer(reportType))
            data.SetTempReportsTimer(actualTime, reportType);

        if (getMSTimeDiff(data.GetTempReportsTimer(reportType), actualTime) < 3000)
        {
            data.SetTempReports(data.GetTempReports(reportType) + 1, reportType);

            if (data.GetTempReports(reportType) < 3)
                return;
        }
        else
        {
            data.SetTempReportsTimer(actualTime, reportType);
            data.SetTempReports(1, reportType);
            return;
        }
    }

    // Use Unix epoch seconds (instead of getMSTime() uptime ms) so creation_time/average stay valid across server restarts.
    uint32 const nowSec = static_cast<uint32>(GameTime::GetGameTime().count());
    if (!data.GetCreationTime() || data.GetCreationTime() > nowSec)
        data.SetCreationTime(nowSec);

    // increasing total_reports
    data.SetTotalReports(data.GetTotalReports() + 1);
    // increasing specific cheat report
    data.SetTypeReports(reportType, data.GetTypeReports(reportType) + 1);
    data.isDirty = true;

    // diff time for average calculation
    uint32 const diffTime = nowSec - data.GetCreationTime();
    if (diffTime > 0)
        data.SetAverage(float(data.GetTotalReports()) / float(diffTime));

    uint32 const totalReports = data.GetTotalReports();
    if (m_maxReportsForDailyReport < totalReports && !data.GetDailyReportState())
    {
        SavePlayerDataDaily(player);
        data.SetDailyReportState(true);
    }

    BuildAndSendReportToIngameGameMasters(player, data, reportType, optMovementInfo, speedRate, clientSpeedRate, extraInfo);

    // Independent repeating milestones (each triggers every N cumulative reports; 0 = disabled).
    // Priority: Ban > Jail > Kick. Ban always jails first if ReportsForJail > 0 and never jailed (or jail milestone also hit).
    uint32 kickCount = data.GetKickCount();
    uint32 jailCount = data.GetJailCount();
    uint32 banCount = data.GetBanCount();
    bool const kickEnabled = m_reportsForKick > 0;
    bool const jailEnabled = m_reportsForJail > 0;
    bool const banEnabled = m_reportsForBan > 0;
    bool const reachedKick = kickEnabled && totalReports >= (kickCount + 1) * m_reportsForKick;
    bool const reachedJail = jailEnabled && totalReports >= (jailCount + 1) * m_reportsForJail;
    bool const reachedBan = banEnabled && totalReports >= (banCount + 1) * m_reportsForBan;

    auto applyJail = [&]()
    {
        LOG_INFO("anticheat.module", "AnticheatMgr:: Reports reached assigned threshhold and counteracted by jailing player {} ({}) (total: {}, jail #{})", player->GetName(), player->GetGUID().ToString(), totalReports, jailCount);

        // GM Jail Location is uncommit and used as default for the jailing. Feel free to commit it out with double forward slashes (//) and uncommit,
        // removing the double forward slashes (//) if you wish to use the other locations.
        WorldLocation loc = WorldLocation(1, 16226.5f, 16403.6f, -64.5f, 3.2f);// GM Jail Location
        //WorldLocation loc = WorldLocation(35, -98.0155, 149.8360,-40.3827, 3.2f);// Alliance Jail Stormwind Stockade Location
        //WorldLocation loc = WorldLocation(0, -11139.1845, -1742.4421, -29.7365, 3.2f);// Horde Jail The Pit of Criminals Location

        player->TeleportTo(loc);
        player->SetHomebind(loc, 876); // GM Jail Homebind location
        player->CastSpell(player, SHACKLES); // Shackle him in place to ensure no exploit happens for jail break attempt

        if (Aura* dungdesert = player->AddAura(LFG_SPELL_DUNGEON_DESERTER, player))
            dungdesert->SetDuration(-1);
        if (Aura* bgdesert = player->AddAura(BG_SPELL_DESERTER, player))
            bgdesert->SetDuration(-1);
        if (Aura* silent = player->AddAura(SILENCED, player))
            silent->SetDuration(-1);

        if (m_announceJail)
        {
            std::string plr = player->GetName();
            std::string tag_colour = "7bbef7";
            std::string plr_colour = "ff0000";
            std::ostringstream stream;
            stream << "|CFF" << plr_colour << "[反外挂]|r|CFF" << tag_colour <<
                " 玩家 |r|cff" << plr_colour << plr << "|r|cff" << tag_colour <<
                " 多次触发反外挂检测，已被监禁。|r";
            sWorldSessionMgr->SendServerMessage(SERVER_MSG_STRING, stream.str().c_str());
        }
        else
        {
            SendMiddleScreenGMMessage("|cFF00FFFF[|cFF60FF00" + player->GetName() + "|cFF00FFFF] 触发反外挂阈值，已自动监禁！");
        }
    };

    if (reachedBan)
    {
        bool const needJailFirst = jailEnabled && (jailCount == 0 || reachedJail);
        if (jailEnabled)
            jailCount = std::max(needJailFirst ? jailCount + 1 : jailCount, totalReports / m_reportsForJail);
        if (kickEnabled)
            kickCount = std::max(kickCount, totalReports / m_reportsForKick);
        banCount = std::max(banCount + 1, totalReports / m_reportsForBan);

        data.SetKickCount(kickCount);
        data.SetJailCount(jailCount);
        data.SetBanCount(banCount);
        data.SetDailyReportState(true);
        SavePlayerDataDaily(player);
        SavePlayerData(player);

        if (needJailFirst)
            applyJail();

        LOG_INFO("anticheat.module", "AnticheatMgr:: Reports reached assigned threshhold and counteracted by banning player {} ({}) (total: {}, ban #{}, jails: {}, kicks: {})", player->GetName(), player->GetGUID().ToString(), totalReports, banCount, jailCount, kickCount);

        std::string accountName;
        AccountMgr::GetName(player->GetSession()->GetAccountId(), accountName);
        sBan->BanAccount(accountName, "0s", "Anticheat module Auto Banned Account for Reach Cheat Threshhold", "Server");

        if (m_announceBan)
        {
            std::string plr = player->GetName();
            std::string tag_colour = "7bbef7";
            std::string plr_colour = "ff0000";
            std::ostringstream stream;
            stream << "|CFF" << plr_colour << "[反外挂]|r|CFF" << tag_colour <<
                " 玩家 |r|cff" << plr_colour << plr << "|r|cff" << tag_colour <<
                " 多次触发反外挂检测，已被封禁。|r";
            sWorldSessionMgr->SendServerMessage(SERVER_MSG_STRING, stream.str().c_str());
        }
        else
        {
            SendMiddleScreenGMMessage("|cFF00FFFF[|cFF60FF00" + player->GetName() + "|cFF00FFFF] 触发反外挂阈值，已自动封禁账号！");
        }
    }
    else if (reachedJail)
    {
        if (kickEnabled)
            kickCount = std::max(kickCount, totalReports / m_reportsForKick);
        jailCount = std::max(jailCount + 1, totalReports / m_reportsForJail);

        data.SetKickCount(kickCount);
        data.SetJailCount(jailCount);
        data.SetDailyReportState(true);
        SavePlayerDataDaily(player);
        SavePlayerData(player);

        applyJail();
    }
    else if (reachedKick)
    {
        kickCount = std::max(kickCount + 1, totalReports / m_reportsForKick);
        data.SetKickCount(kickCount);
        data.SetDailyReportState(true);
        SavePlayerDataDaily(player);
        SavePlayerData(player);

        LOG_INFO("anticheat.module", "AnticheatMgr:: Reports reached assigned threshhold and counteracted by kicking player {} ({}) (total: {}, kick #{})", player->GetName(), player->GetGUID().ToString(), totalReports, kickCount);

        player->GetSession()->KickPlayer(true);
        if (m_announceKick)
        {
            std::string plr = player->GetName();
            std::string tag_colour = "7bbef7";
            std::string plr_colour = "ff0000";
            std::ostringstream stream;
            stream << "|CFF" << plr_colour << "[反外挂]|r|CFF" << tag_colour <<
                " 玩家 |r|cff" << plr_colour << plr << "|r|cff" << tag_colour <<
                " 多次触发反外挂检测，已被踢出游戏。|r";
            sWorldSessionMgr->SendServerMessage(SERVER_MSG_STRING, stream.str().c_str());
        }
        else
        {
            SendMiddleScreenGMMessage("|cFF00FFFF[|cFF60FF00" + player->GetName() + "|cFF00FFFF] 触发反外挂阈值，已自动踢出！");
        }
    }
}

void AnticheatMgr::AnticheatGlobalCommand(ChatHandler* handler)
{
    // save All Anticheat Player Data before displaying global stats
    WorldSessionMgr::SessionMap const& sessionMap = sWorldSessionMgr->GetAllSessions();
    for (WorldSessionMgr::SessionMap::const_iterator itr = sessionMap.begin(); itr != sessionMap.end(); ++itr)
    {
        if (Player* plr = itr->second->GetPlayer())
        {
            sAnticheatMgr->SavePlayerData(plr);
            sAnticheatMgr->SavePlayerDataDaily(plr);
        }
    }

    if (QueryResult resultDB = CharacterDatabase.Query("SELECT `guid`, `average`, `total_reports` FROM `players_reports_status` WHERE `total_reports` != 0 ORDER BY `total_reports` DESC LIMIT 3;"))
    {
        handler->PSendSysMessage("=============================");
        handler->PSendSysMessage("违规次数最多的在线玩家:");
        do
        {
            Field* fieldsDB = resultDB->Fetch();

            ObjectGuid guid = ObjectGuid::Create<HighGuid::Player>(fieldsDB[0].Get<uint32>());
            float average = fieldsDB[1].Get<float>();
            uint32 total_reports = fieldsDB[2].Get<uint32>();

            if (Player* player = ObjectAccessor::FindConnectedPlayer(guid))
                handler->PSendSysMessage("玩家: {} 累计次数: {} 平均频率: {}", handler->playerLink(player->GetName()), total_reports, average);

        } while (resultDB->NextRow());
    }
    else
    {
        // this should never happen
        handler->PSendSysMessage("未找到违规记录。");
        return;
    }
}

void AnticheatMgr::AnticheatDeleteCommand(ObjectGuid guid)
{
    auto resetData = [](AnticheatData& data)
    {
        data.SetTotalReports(0);
        data.SetAverage(0);
        data.SetCreationTime(0);
        data.SetKickCount(0);
        data.SetJailCount(0);
        data.SetBanCount(0);
        data.SetDailyReportState(false);
        data.isDirty = false;
        for (uint8 i = 0; i < MAX_REPORT_TYPES; i++)
        {
            data.SetTempReports(0, i);
            data.SetTempReportsTimer(0, i);
            data.SetTypeReports(i, 0);
        }
    };

    if (!guid)
    {
        for (auto& [k, data] : m_Players)
            resetData(data);
        CharacterDatabase.Execute("DELETE FROM `players_reports_status`;");
        CharacterDatabase.Execute("DELETE FROM `daily_players_reports`;");
    }
    else
    {
        resetData(m_Players[guid]);
        CharacterDatabase.Execute("DELETE FROM `players_reports_status` WHERE `guid` = {};", guid.GetCounter());
        CharacterDatabase.Execute("DELETE FROM `daily_players_reports` WHERE `guid` = {};", guid.GetCounter());
    }
}

void AnticheatMgr::AnticheatPurgeCommand(ChatHandler* /*handler*/)
{
    CharacterDatabase.Execute("TRUNCATE TABLE `daily_players_reports`;");
    for (auto& [k, data] : m_Players)
    {
        data.SetDailyReportState(false);
        data.isDirty = false;
        data.SetTotalReports(0);
        data.SetAverage(0);
        data.SetCreationTime(0);
        data.SetKickCount(0);
        data.SetJailCount(0);
        data.SetBanCount(0);
        for (uint8 i = 0; i < MAX_REPORT_TYPES; i++)
        {
            data.SetTempReports(0, i);
            data.SetTempReportsTimer(0, i);
            data.SetTypeReports(i, 0);
        }
    }
}

void AnticheatMgr::ResetDailyReportStates()
{
    for (auto& [k, data] : m_Players)
        data.SetDailyReportState(false);
}

//读取配置文件中的免疫法术ID列表，并解析为整数ID存储在对应的向量中
void AnticheatMgr::LoadConfig()
{
    m_enabled = sConfigMgr->GetOption<bool>("Anticheat.Enabled", true);
    m_enabledOnGmAccounts = sConfigMgr->GetOption<bool>("Anticheat.EnabledOnGmAccounts", false);
    m_loginMessage = sConfigMgr->GetOption<bool>("Anticheat.LoginMessage", true);
    m_saveReportsTime = sConfigMgr->GetOption<uint32>("Anticheat.SaveReportsTime", 60);
    m_maxReportsForDailyReport = sConfigMgr->GetOption<uint32>("Anticheat.MaxReportsForDailyReport", 70);
    m_detectSpeedHack = sConfigMgr->GetOption<bool>("Anticheat.DetectSpeedHack", true);
    m_detectFlyHack = sConfigMgr->GetOption<bool>("Anticheat.DetectFlyHack", true);
    m_stricterFlyHackCheck = sConfigMgr->GetOption<bool>("Anticheat.StricterFlyHackCheck", false);
    m_detectJumpHack = sConfigMgr->GetOption<bool>("Anticheat.DetectJumpHack", true);
    m_stricterDetectJumpHack = sConfigMgr->GetOption<bool>("Anticheat.StricterDetectJumpHack", true);
    m_detectTelePlaneHack = sConfigMgr->GetOption<bool>("Anticheat.DetectTelePlaneHack", true);
    m_detectClimbHack = sConfigMgr->GetOption<bool>("Anticheat.DetectClimbHack", true);
    m_detectTelePortHack = sConfigMgr->GetOption<bool>("Anticheat.DetectTelePortHack", true);
    m_ignoreControlHack = sConfigMgr->GetOption<bool>("Anticheat.IgnoreControlHack", true);
    m_detectGravityHack = sConfigMgr->GetOption<bool>("Anticheat.DetectGravityHack", true);
    m_detectWaterWalkHack = sConfigMgr->GetOption<bool>("Anticheat.DetectWaterWalkHack", true);
    m_detectZaxisHack = sConfigMgr->GetOption<bool>("Anticheat.DetectZaxisHack", true);
    m_antiSwimHack = sConfigMgr->GetOption<bool>("Anticheat.AntiSwimHack", true);
    m_antiKnockBack = sConfigMgr->GetOption<bool>("Anticheat.AntiKnockBack", true);
    m_noFallDamage = sConfigMgr->GetOption<bool>("Anticheat.NoFallDamage", true);
    m_detectBGStartHack = sConfigMgr->GetOption<bool>("Anticheat.DetectBGStartHack", true);

    m_alertFrequencies[SPEED_HACK_REPORT] = std::max(1u, sConfigMgr->GetOption<uint32>("Anticheat.AlertFrequency.Speed", 5));
    m_alertFrequencies[FLY_HACK_REPORT] = std::max(1u, sConfigMgr->GetOption<uint32>("Anticheat.AlertFrequency.Fly", 5));
    m_alertFrequencies[WALK_WATER_HACK_REPORT] = std::max(1u, sConfigMgr->GetOption<uint32>("Anticheat.AlertFrequency.WaterWalk", 5));
    m_alertFrequencies[JUMP_HACK_REPORT] = std::max(1u, sConfigMgr->GetOption<uint32>("Anticheat.AlertFrequency.Jump", 5));
    m_alertFrequencies[TELEPORT_PLANE_HACK_REPORT] = std::max(1u, sConfigMgr->GetOption<uint32>("Anticheat.AlertFrequency.TeleportToPlane", 1));
    m_alertFrequencies[CLIMB_HACK_REPORT] = std::max(1u, sConfigMgr->GetOption<uint32>("Anticheat.AlertFrequency.Climb", 5));
    m_alertFrequencies[TELEPORT_HACK_REPORT] = std::max(1u, sConfigMgr->GetOption<uint32>("Anticheat.AlertFrequency.Teleport", 1));
    m_alertFrequencies[IGNORE_CONTROL_REPORT] = std::max(1u, sConfigMgr->GetOption<uint32>("Anticheat.AlertFrequency.IgnoreControl", 5));
    m_alertFrequencies[ZAXIS_HACK_REPORT] = std::max(1u, sConfigMgr->GetOption<uint32>("Anticheat.AlertFrequency.ZAxis", 5));
    m_alertFrequencies[ANTISWIM_HACK_REPORT] = std::max(1u, sConfigMgr->GetOption<uint32>("Anticheat.AlertFrequency.AntiSwim", 5));
    m_alertFrequencies[GRAVITY_HACK_REPORT] = std::max(1u, sConfigMgr->GetOption<uint32>("Anticheat.AlertFrequency.Gravity", 5));
    m_alertFrequencies[ANTIKNOCK_BACK_HACK_REPORT] = std::max(1u, sConfigMgr->GetOption<uint32>("Anticheat.AlertFrequency.Antiknockback", 1));
    m_alertFrequencies[NO_FALL_DAMAGE_HACK_REPORT] = std::max(1u, sConfigMgr->GetOption<uint32>("Anticheat.AlertFrequency.NoFallDamage", 1));

    float const tolerancePct = std::max(0.0f, sConfigMgr->GetOption<float>("Anticheat.SpeedLimitTolerance", 0.0f));
    float const baseMarginPct = std::max(0.0f, sConfigMgr->GetOption<float>("Anticheat.SpeedBaseMarginPct", 8.0f));
    m_speedAllowedMultiplier = 1.0f + (baseMarginPct + tolerancePct) * 0.01f;

    m_reportsForKick = sConfigMgr->GetOption<uint32>("Anticheat.ReportsForKick", 30);
    m_announceKick = sConfigMgr->GetOption<bool>("Anticheat.AnnounceKick", false);
    m_reportsForJail = sConfigMgr->GetOption<uint32>("Anticheat.ReportsForJail", 50);
    m_announceJail = sConfigMgr->GetOption<bool>("Anticheat.AnnounceJail", false);
    m_reportsForBan = sConfigMgr->GetOption<uint32>("Anticheat.ReportsForBan", 70);
    m_announceBan = sConfigMgr->GetOption<bool>("Anticheat.AnnounceBan", false);

    ParseSpellIds(sConfigMgr->GetOption<std::string>("Anticheat.ExemptSpeedAuraIDs", ""), m_exemptSpeedAuraIds);
    ParseSpellIds(sConfigMgr->GetOption<std::string>("Anticheat.ExemptFlyAuraIDs", ""), m_exemptFlyAuraIds);
    ParseSpellIds(sConfigMgr->GetOption<std::string>("Anticheat.ExemptTeleportAuraIDs", ""), m_exemptTeleportAuraIds);
    ParseSpellIds(sConfigMgr->GetOption<std::string>("Anticheat.ExemptCastSpellIDs", ""), m_exemptCastSpellIds);

    LOG_INFO("module", "Anticheat: Loaded exemptions - speed aura: {}, fly aura: {}, teleport aura: {}, cast spell: {}.",
        m_exemptSpeedAuraIds.size(), m_exemptFlyAuraIds.size(), m_exemptTeleportAuraIds.size(), m_exemptCastSpellIds.size());
}

void AnticheatMgr::ParseSpellIds(const std::string& configStr, std::vector<uint32>& idList)
{
    idList.clear();
    if (configStr.empty())
        return;

    // Original delimiter is ',' only; trim spaces/quotes and validate tokens safely instead of throwing.
    std::istringstream stream(configStr);
    std::string token;
    while (std::getline(stream, token, ','))
    {
        token.erase(std::remove_if(token.begin(), token.end(), [](unsigned char ch) { return std::isspace(ch) || ch == '"' || ch == '\''; }), token.end());
        if (token.empty())
            continue;
        try
        {
            size_t pos = 0;
            unsigned long val = std::stoul(token, &pos);
            if (pos == token.size() && val > 0)
                idList.push_back(static_cast<uint32>(val));
            else
                LOG_ERROR("module", "Anticheat: Invalid spell/aura ID '{}' in config, skipped.", token);
        }
        catch (std::exception const&)
        {
            LOG_ERROR("module", "Anticheat: Invalid spell/aura ID '{}' in config, skipped.", token);
        }
    }
}
