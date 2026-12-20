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
#include "SpellAuraEffects.h"
#include "StringFormat.h"
#include "DatabaseEnv.h"
#include "WorldSessionMgr.h"

// Compile-time lag/ACK grace window tunables (adjust before compiling; zero runtime config overhead).
// Speed downgrade/teleport grace: max(MIN, min(latency, MAX_LATENCY) * 2 + 500).
// Recommended range: MIN 1000-2000ms, MAX_LATENCY 1500-2500ms (effective cap 3500-5500ms).
constexpr uint32 SPEED_GRACE_MIN_MS         = 1500u;
constexpr uint32 SPEED_GRACE_MAX_LATENCY_MS = 2000u;

// Root / knockback in-flight ACK grace: clamp(latency * 2 + 300, MIN, MAX).
// Recommended range: MIN 500-1000ms, MAX 2000-3500ms (too high weakens root/knockback detection).
constexpr uint32 CONTROL_GRACE_MIN_MS       = 500u;
constexpr uint32 CONTROL_GRACE_MAX_MS       = 3000u;

// Teleport packet-loss recovery window & cooldown (dual client+server clock).
// Recommended range: MAX_DT 2500-4000ms (keeps on-foot 3.5s < 50 yd), COOLDOWN 8000-15000ms.
constexpr uint32 TELEPORT_LAG_MAX_DT_MS     = 3500u;
constexpr uint32 TELEPORT_LAG_COOLDOWN_MS   = 10000u;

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

static void SaveReportRow(char const* tableName, uint32 guidLow, AnticheatData const& playerData)
{
    uint64 const escalationState = PackEscalationState(playerData.GetKickCount(), playerData.GetJailCount(), playerData.GetBanCount());
    // Reuse existing counter_measures_reports column (no DB schema change) to persist Kick/Jail/Ban counts across relogs/restarts.
    //                                                    1       2         3            4           5            6                 7                     8             9               10              11                   12           13              14               15                     16                     17                 18                         19
    CharacterDatabase.Execute("REPLACE INTO {} (guid,average,total_reports,speed_reports,fly_reports,jump_reports,waterwalk_reports,teleportplane_reports,climb_reports,teleport_reports,ignorecontrol_reports,zaxis_reports,antiswim_reports,gravity_reports,antiknockback_reports,no_fall_damage_reports,op_ack_hack_reports,counter_measures_reports,creation_time) VALUES ({},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{});",
        tableName, guidLow, playerData.GetAverage(), playerData.GetTotalReports(),
        playerData.GetTypeReports(SPEED_HACK_REPORT), playerData.GetTypeReports(FLY_HACK_REPORT),
        playerData.GetTypeReports(JUMP_HACK_REPORT), playerData.GetTypeReports(WALK_WATER_HACK_REPORT),
        playerData.GetTypeReports(TELEPORT_PLANE_HACK_REPORT), playerData.GetTypeReports(CLIMB_HACK_REPORT),
        playerData.GetTypeReports(TELEPORT_HACK_REPORT), playerData.GetTypeReports(IGNORE_CONTROL_REPORT),
        playerData.GetTypeReports(ZAXIS_HACK_REPORT), playerData.GetTypeReports(ANTISWIM_HACK_REPORT),
        playerData.GetTypeReports(GRAVITY_HACK_REPORT), playerData.GetTypeReports(ANTIKNOCK_BACK_HACK_REPORT),
        playerData.GetTypeReports(NO_FALL_DAMAGE_HACK_REPORT), playerData.GetTypeReports(OP_ACK_HACK_REPORT),
        escalationState, playerData.GetCreationTime());
}

static void ResetReportData(AnticheatData& data)
{
    data.SetTotalReports(0);
    data.SetAverage(0);
    data.SetCreationTime(0);
    data.SetKickCount(0);
    data.SetJailCount(0);
    data.SetBanCount(0);
    data.isDirty = false;
    for (uint8 i = 0; i < MAX_REPORT_TYPES; i++)
    {
        data.SetTempReports(0, i);
        data.SetTempReportsTimer(0, i);
        data.SetTypeReports(i, 0);
    }
}

enum Spells : uint32
{
    SHACKLES = 38505,
    LFG_SPELL_DUNGEON_DESERTER = 71041,
    BG_SPELL_DESERTER = 26013,
    SILENCED = 23207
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
            if (player->IsInWorld() && (m_alertBroadcastAll || !AccountMgr::IsPlayerAccount(player->GetSession()->GetSecurity())))
                exec(player);
}

// Stack-allocated lazy per-packet snapshot: each player state/aura/terrain check runs at most once per packet.
struct MoveFrameCtx
{
    Player* player;
    uint32 nowMs;
    LiquidStatus liquidStatus;
    bool canTeleport;
    bool moved2d;

    int8 hasFlightAura = -1;
    int8 hasFeatherFall = -1;
    int8 hasSafeFall = -1;
    int8 hasWaterWalk = -1;
    int8 hasGhost = -1;
    int8 inWater = -1;
    int8 isFlying = -1;
    int8 isFalling = -1;
    int8 exemptFlyAura = -1;
    int8 exemptTeleportAura = -1;
    bool hasAreaId = false;
    bool hasFloorZ = false;
    uint32 areaId = 0;
    float floorZ = 0.0f;

    bool HasFlightAura()
    {
        if (hasFlightAura < 0)
        {
            hasFlightAura = (player->HasAuraType(SPELL_AURA_FLY)
                || player->HasAuraType(SPELL_AURA_MOD_INCREASE_FLIGHT_SPEED)
                || player->HasAuraType(SPELL_AURA_MOD_INCREASE_MOUNTED_FLIGHT_SPEED)
                || player->HasAuraType(SPELL_AURA_MOD_FLIGHT_SPEED_ALWAYS)
                || player->HasAuraType(SPELL_AURA_MOD_MOUNTED_FLIGHT_SPEED_ALWAYS)) ? 1 : 0;
        }
        return hasFlightAura != 0;
    }
    bool HasFeatherFall()
    {
        if (hasFeatherFall < 0) hasFeatherFall = player->HasAuraType(SPELL_AURA_FEATHER_FALL) ? 1 : 0;
        return hasFeatherFall != 0;
    }
    bool HasSafeFall()
    {
        if (hasSafeFall < 0) hasSafeFall = player->HasAuraType(SPELL_AURA_SAFE_FALL) ? 1 : 0;
        return hasSafeFall != 0;
    }
    bool HasWaterWalk()
    {
        if (hasWaterWalk < 0) hasWaterWalk = player->HasAuraType(SPELL_AURA_WATER_WALK) ? 1 : 0;
        return hasWaterWalk != 0;
    }
    bool HasGhost()
    {
        if (hasGhost < 0) hasGhost = player->HasAuraType(SPELL_AURA_GHOST) ? 1 : 0;
        return hasGhost != 0;
    }
    bool IsInWater()
    {
        if (inWater < 0) inWater = player->IsInWater() ? 1 : 0;
        return inWater != 0;
    }
    bool IsFlying()
    {
        if (isFlying < 0) isFlying = player->IsFlying() ? 1 : 0;
        return isFlying != 0;
    }
    bool IsFalling()
    {
        if (isFalling < 0) isFalling = player->IsFalling() ? 1 : 0;
        return isFalling != 0;
    }
    bool HasExemptFlyAura(std::vector<uint32> const& list)
    {
        if (exemptFlyAura < 0)
        {
            exemptFlyAura = 0;
            for (uint32 spellId : list)
                if (player->HasAura(spellId)) { exemptFlyAura = 1; break; }
        }
        return exemptFlyAura != 0;
    }
    bool HasExemptTeleportAura(std::vector<uint32> const& list)
    {
        if (exemptTeleportAura < 0)
        {
            exemptTeleportAura = 0;
            for (uint32 spellId : list)
                if (player->HasAura(spellId)) { exemptTeleportAura = 1; break; }
        }
        return exemptTeleportAura != 0;
    }
    uint32 GetAreaId()
    {
        if (!hasAreaId) { areaId = player->GetAreaId(); hasAreaId = true; }
        return areaId;
    }
    float GetFloorZ()
    {
        if (!hasFloorZ) { floorZ = player->GetFloorZ(); hasFloorZ = true; }
        return floorZ;
    }
};

void AnticheatMgr::StartHackDetection(Player* player, MovementInfo const& movementInfo, uint32 opcode)
{
    if (!m_enabled || player->IsGameMaster())
        return;

    AnticheatData& data = m_Players[player->GetGUID()];
    uint32 const nowMs = getMSTime();

    // Early-exit once for flight paths, transports, vehicles, and static elevators (avoids 8x IsOnValidTransport checks).
    if (player->IsInFlight() || player->GetTransport() || player->GetVehicle()
        || IsOnValidTransport(player, movementInfo) || IsOnValidTransport(player, data.GetLastMovementInfo()))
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
    Position const& lastPos = data.GetLastMovementInfo().pos;
    MoveFrameCtx ctx{
        player,
        nowMs,
        player->GetLiquidData().Status,
        player->CanTeleport(),
        (movementInfo.pos.GetPositionX() != lastPos.GetPositionX() || movementInfo.pos.GetPositionY() != lastPos.GetPositionY())
    };

    // Run SpeedHack before TeleportHack so dismount/airborne grace is latched before packet-loss recovery checks.
    SpeedHackDetection(player, data, movementInfo, opcode, ctx);
    TeleportHackDetection(player, movementInfo, data, ctx);
    FlyHackDetection(player, movementInfo, data, ctx);
    JumpHackDetection(player, movementInfo, opcode, data, ctx);
    TeleportPlaneHackDetection(player, movementInfo, opcode, data, ctx);
    ClimbHackDetection(player, movementInfo, opcode, data, ctx);
    IgnoreControlHackDetection(player, movementInfo, opcode, data, ctx);
    GravityHackDetection(player, movementInfo, data, ctx);
    if (ctx.liquidStatus == LIQUID_MAP_WATER_WALK)
    {
        WalkOnWaterHackDetection(player, movementInfo, data, ctx);
    }
    else
    {
        ZAxisHackDetection(player, movementInfo, data, ctx);
    }
    if (ctx.liquidStatus == LIQUID_MAP_UNDER_WATER)
    {
        AntiSwimHackDetection(player, movementInfo, opcode, data, ctx);
    }
    AntiKnockBackHackDetection(player, movementInfo, opcode, data, ctx);
    NoFallDamageDetection(player, movementInfo, data, ctx);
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

void AnticheatMgr::BuildAndSendReportToIngameGameMasters(Player* player, AnticheatData const& data, ReportTypes reportType, std::string const& detail)
{
    uint32 const counter = data.GetTypeReports(reportType);
    uint32 const totalReports = data.GetTotalReports();
    uint32 const alertFreq = GetAlertFrequencyConfigFromReportType(reportType);

    // Always alert on the 1st trigger, then every alertFreq triggers (e.g. N=5 -> #1, #6, #11, ...).
    if (counter > 0 && (counter - 1) % alertFreq == 0)
    {
        const char* reportName = GetReportNameFromReportType(reportType);
        std::string const& playerName = player->GetName();
        uint32 const latency = player->GetSession()->GetLatency();

        std::string goXYZ = ".go xyz " + std::to_string(player->GetPositionX()) + " " + std::to_string(player->GetPositionY()) + " " + std::to_string(player->GetPositionZ() + 1.0f) + " " + std::to_string(player->GetMapId()) + " " + std::to_string(player->GetOrientation());
        LOG_INFO("anticheat.module", "AnticheatMgr:: {} detected player {} ({}) #{} (total: {}) - Latency: {} ms - IP: {}{} - Cheat Flagged At: {}",
            reportName, playerName, player->GetGUID().ToString(), counter, totalReports, latency, player->GetSession()->GetRemoteAddress().c_str(), detail, goXYZ);
        DoToAllGMs([&](Player* p)
            {
                ChatHandler chat(p->GetSession());
                chat.PSendSysMessage("{} 命中反外挂类型 {} 第{}次(累计{}) 延迟: {}ms{}", chat.playerLink(playerName), reportName, counter, totalReports, latency, detail);
            });
    }
}

namespace
{
    constexpr uint32 REAL_MOVING_FLAGS =
        MOVEMENTFLAG_FORWARD | MOVEMENTFLAG_BACKWARD | MOVEMENTFLAG_STRAFE_LEFT | MOVEMENTFLAG_STRAFE_RIGHT |
        MOVEMENTFLAG_FALLING | MOVEMENTFLAG_FALLING_FAR | MOVEMENTFLAG_ASCENDING | MOVEMENTFLAG_DESCENDING;

    inline bool IsGraceActive(uint32 nowMs, uint32 untilMs)
    {
        return untilMs != 0 && static_cast<int32>(untilMs - nowMs) > 0;
    }

    inline uint32 ComputeSpeedGraceMs(uint32 latencyMs)
    {
        uint32 clamped = std::min<uint32>(latencyMs, SPEED_GRACE_MAX_LATENCY_MS);
        return std::max<uint32>(SPEED_GRACE_MIN_MS, clamped * 2u + 500u);
    }

    inline uint32 ComputeControlGraceMs(uint32 latencyMs)
    {
        return std::clamp<uint32>(latencyMs * 2u + 300u, CONTROL_GRACE_MIN_MS, CONTROL_GRACE_MAX_MS);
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
            case MOVE_WALK:   return "走";
            case MOVE_RUN:    return "跑";
            case MOVE_SWIM:   return "游";
            case MOVE_FLIGHT: return "飞";
            default:          return "其他";
        }
    }

    // Cold-path formatters (only called when a cheat alert fires).
    std::string FormatMovementFlags(uint32 flags)
    {
        static constexpr std::pair<uint32, const char*> kFlagNames[] =
        {
            { MOVEMENTFLAG_FORWARD,         "前" },
            { MOVEMENTFLAG_BACKWARD,        "后" },
            { MOVEMENTFLAG_STRAFE_LEFT,     "左平移" },
            { MOVEMENTFLAG_STRAFE_RIGHT,    "右平移" },
            { MOVEMENTFLAG_WALKING,         "走" },
            { MOVEMENTFLAG_ONTRANSPORT,     "乘载" },
            { MOVEMENTFLAG_DISABLE_GRAVITY, "失重" },
            { MOVEMENTFLAG_ROOT,            "定身" },
            { MOVEMENTFLAG_FALLING,         "下落" },
            { MOVEMENTFLAG_FALLING_FAR,     "高坠" },
            { MOVEMENTFLAG_SWIMMING,        "游泳" },
            { MOVEMENTFLAG_ASCENDING,       "上升" },
            { MOVEMENTFLAG_DESCENDING,      "下降" },
            { MOVEMENTFLAG_CAN_FLY,         "可飞" },
            { MOVEMENTFLAG_FLYING,          "飞行" },
            { MOVEMENTFLAG_WATERWALKING,    "水行" },
            { MOVEMENTFLAG_FALLING_SLOW,    "缓落" },
        };
        std::string out;
        for (auto const& [bit, label] : kFlagNames)
        {
            if (flags & bit)
            {
                if (!out.empty())
                    out += '+';
                out += label;
            }
        }
        return out.empty() ? Acore::StringFormat("0x{:X}", flags) : out;
    }

    std::string FormatMoveOpcode(uint32 opcode)
    {
        switch (opcode)
        {
            case MSG_MOVE_START_FORWARD:               return "开始前进";
            case MSG_MOVE_START_BACKWARD:              return "开始后退";
            case MSG_MOVE_STOP:                        return "停止";
            case MSG_MOVE_START_STRAFE_LEFT:           return "开始左平移";
            case MSG_MOVE_START_STRAFE_RIGHT:          return "开始右平移";
            case MSG_MOVE_STOP_STRAFE:                 return "停止平移";
            case MSG_MOVE_JUMP:                        return "跳跃";
            case MSG_MOVE_START_TURN_LEFT:             return "开始左转";
            case MSG_MOVE_START_TURN_RIGHT:            return "开始右转";
            case MSG_MOVE_STOP_TURN:                   return "停止转向";
            case MSG_MOVE_FALL_LAND:                   return "落地";
            case MSG_MOVE_START_SWIM:                  return "开始游泳";
            case MSG_MOVE_STOP_SWIM:                   return "停止游泳";
            case MSG_MOVE_START_ASCEND:                return "开始上升";
            case MSG_MOVE_STOP_ASCEND:                 return "停止上升";
            case MSG_MOVE_START_DESCEND:               return "开始下降";
            case MSG_MOVE_SET_FACING:                  return "转向";
            case MSG_MOVE_SET_PITCH:                   return "俯仰";
            case MSG_MOVE_HEARTBEAT:                   return "心跳";
            case CMSG_FORCE_RUN_SPEED_CHANGE_ACK:      return "跑速确认";
            case CMSG_FORCE_WALK_SPEED_CHANGE_ACK:     return "走速确认";
            case CMSG_FORCE_RUN_BACK_SPEED_CHANGE_ACK: return "后退速确认";
            case CMSG_FORCE_SWIM_SPEED_CHANGE_ACK:     return "游速确认";
            case CMSG_FORCE_SWIM_BACK_SPEED_CHANGE_ACK:return "游退速确认";
            case CMSG_FORCE_FLIGHT_SPEED_CHANGE_ACK:   return "飞速确认";
            case CMSG_FORCE_FLIGHT_BACK_SPEED_CHANGE_ACK:return "飞退速确认";
            case CMSG_FORCE_MOVE_ROOT_ACK:             return "定身确认";
            case CMSG_FORCE_MOVE_UNROOT_ACK:           return "解定确认";
            default: return Acore::StringFormat("0x{:X}", opcode);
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

void AnticheatMgr::SpeedHackDetection(Player* player, AnticheatData& data, MovementInfo const& movementInfo, uint32 opcode, MoveFrameCtx& ctx)
{
    if (!m_detectSpeedHack)
        return;

    uint32 const mapId = player->GetMapId();
    uint32 const nowMs = ctx.nowMs;

    // First sample, map change, server teleport, or exempt speed grace: reset baseline only.
    if (ctx.canTeleport || !data.hasSpeedBase || data.speedBaseMapId != mapId ||
        IsGraceActive(nowMs, data.externalSpeedGraceUntil))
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
        // Track repeated client clock rollbacks (3+ in 3s) instead of letting spoofed -1ms timestamps reset baseline for free.
        if (data.timeRollbackWindowMs == 0 || static_cast<int32>(nowMs - data.timeRollbackWindowMs) >= 3000)
        {
            data.timeRollbackWindowMs = nowMs;
            data.timeRollbackCount = 1;
        }
        else if (++data.timeRollbackCount >= 3)
        {
            data.timeRollbackCount = 0;
            BuildReport(player, SPEED_HACK_REPORT, Acore::StringFormat(" 时钟异常回退 差:{}ms 状态:{} 指令:{}", signedTimeDiff, FormatMovementFlags(movementInfo.flags), FormatMoveOpcode(opcode)), &data);
        }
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
            // Only decay debt when actually stopped, so alternating START_FORWARD cannot drain overspeed debt.
            if (!isMoving && data.overspeedDebt > 0.0f && timeDiff > 0)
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
        std::string detail = Acore::StringFormat(" 限速:{:.2f} 实测:{:.2f} [{}:{}ms 距:{:.2f} 超:{:.2f} 状态:{} 指令:{}]",
            allowedSpeed, clientSpeedRate, GetMoveTypeName(moveType), timeDiff, dist, data.overspeedDebt, FormatMovementFlags(movementInfo.flags), FormatMoveOpcode(opcode));
        BuildReport(player, SPEED_HACK_REPORT, detail, &data);
    }

    finalizeFrame();
}

void AnticheatMgr::FlyHackDetection(Player* player, MovementInfo const& movementInfo, AnticheatData& data, MoveFrameCtx& ctx)
{
    if (!m_detectFlyHack)
        return;

    /*Thanks to @LilleCarl for info to check extra flag*/
    bool stricterChecks = true;
    if (m_stricterFlyHackCheck)
    {
        stricterChecks = !(movementInfo.HasMovementFlag(MOVEMENTFLAG_ASCENDING | MOVEMENTFLAG_DESCENDING) && !ctx.IsInWater());
    }

    if (!movementInfo.HasMovementFlag(MOVEMENTFLAG_CAN_FLY) && !movementInfo.HasMovementFlag(MOVEMENTFLAG_FLYING) && stricterChecks)
        return;

    if (ctx.HasExemptFlyAura(m_exemptFlyAuraIds) || ctx.HasFlightAura())
        return;

    float const aboveFloor = movementInfo.pos.GetPositionZ() - ctx.GetFloorZ();
    BuildReport(player, FLY_HACK_REPORT, Acore::StringFormat(" 离地:{:.2f} 状态:{}", aboveFloor, FormatMovementFlags(movementInfo.flags)), &data);
}

void AnticheatMgr::JumpHackDetection(Player* player, MovementInfo const& movementInfo, uint32 opcode, AnticheatData& data, MoveFrameCtx& ctx)
{
    if (!m_detectJumpHack)
        return;

    if (data.GetLastOpcode() == MSG_MOVE_JUMP && opcode == MSG_MOVE_JUMP)
    {
        if (!movementInfo.HasMovementFlag(MOVEMENTFLAG_SWIMMING | MOVEMENTFLAG_CAN_FLY | MOVEMENTFLAG_FLYING)
            && !ctx.IsInWater() && !ctx.IsFlying() && !ctx.HasFlightAura())
        {
            BuildReport(player, JUMP_HACK_REPORT, Acore::StringFormat(" 连续跳跃 指令:{}", FormatMoveOpcode(opcode)), &data);
        }
        return;
    }

    // Cheap guards first so disabled stricter check / ground movement skip GetMapHeight and GetWaterLevel completely.
    if (!m_stricterDetectJumpHack || !ctx.moved2d)
        return;

    if (data.GetLastOpcode() == MSG_MOVE_JUMP && !ctx.IsFalling())
        return;

    if (!player->HasUnitMovementFlag(MOVEMENTFLAG_DISABLE_GRAVITY) && movementInfo.jump.zspeed < -10.0f)
        return;

    if ((movementInfo.flags & (MOVEMENTFLAG_CAN_FLY | MOVEMENTFLAG_FLYING)) != 0)
        return;

    if (ctx.IsInWater() || movementInfo.pos.GetPositionZ() < player->GetPositionZ())
        return;

    if (ctx.HasFlightAura() || ctx.HasWaterWalk() || ctx.HasFeatherFall() || ctx.HasSafeFall())
        return;

    if (ctx.GetAreaId() == 4273) //Celestial Planetarium Observer Battle has a narrow path that false flags
        return;

    if (movementInfo.pos.GetPositionZ() - 7.0f < player->GetMap()->GetWaterLevel(movementInfo.pos.GetPositionX(), movementInfo.pos.GetPositionY()))
        return;

    float const mapHeight = player->GetMapHeight(movementInfo.pos.GetPositionX(), movementInfo.pos.GetPositionY(), movementInfo.pos.GetPositionZ());
    if (mapHeight <= INVALID_HEIGHT)
        return;

    float const ground_Z = movementInfo.pos.GetPositionZ() - mapHeight;
    if (ground_Z > 5.0f)
        BuildReport(player, JUMP_HACK_REPORT, Acore::StringFormat(" 空中起跳 离地:{:.2f} z:{:.2f}", ground_Z, movementInfo.pos.GetPositionZ()), &data);
}

void AnticheatMgr::TeleportPlaneHackDetection(Player* player, MovementInfo const& movementInfo, uint32 opcode, AnticheatData& data, MoveFrameCtx& ctx)
{
    // Ordered cheapest/highest-rejection first so aura/area/terrain lookups only run on grounded non-exempt moves.
    if (!m_detectTelePlaneHack || !ctx.moved2d)
        return;

    if (data.GetLastOpcode() == MSG_MOVE_JUMP || opcode == MSG_MOVE_FALL_LAND)
        return;

    if (ctx.liquidStatus == LIQUID_MAP_ABOVE_WATER)
        return;

    if (movementInfo.HasMovementFlag(MOVEMENTFLAG_FALLING | MOVEMENTFLAG_SWIMMING | MOVEMENTFLAG_CAN_FLY | MOVEMENTFLAG_FLYING | MOVEMENTFLAG_ASCENDING | MOVEMENTFLAG_DESCENDING))
        return;

    if (data.GetLastMovementInfo().HasMovementFlag(MOVEMENTFLAG_CAN_FLY | MOVEMENTFLAG_FLYING | MOVEMENTFLAG_FALLING))
        return;

    if (ctx.IsFlying() || ctx.IsFalling())
        return;

    if (ctx.HasFlightAura() || ctx.HasWaterWalk() || ctx.HasGhost() || player->HasAuraType(SPELL_AURA_WATER_BREATHING))
        return;

    if (ctx.HasExemptFlyAura(m_exemptFlyAuraIds) || ctx.HasExemptTeleportAura(m_exemptTeleportAuraIds))
        return;

    if (ctx.GetAreaId() == 4273) //Celestial Planetarium Observer Battle has a narrow path that false flags
        return;

    float const pos_z = player->GetPositionZ();
    float const ground_Z = ctx.GetFloorZ();
    float const groundZ = player->GetMapHeight(player->GetPositionX(), player->GetPositionY(), MAX_HEIGHT);
    float const floorZ = player->GetMapHeight(player->GetPositionX(), player->GetPositionY(), pos_z);
    if (ground_Z <= INVALID_HEIGHT || groundZ <= INVALID_HEIGHT || floorZ <= INVALID_HEIGHT)
        return;

    // More than 2 yd above or below ground.
    if (groundZ == floorZ && fabs(ground_Z - pos_z) > 2.0f)
    {
        BuildReport(player, TELEPORT_PLANE_HACK_REPORT, Acore::StringFormat(" 地面Z:{:.2f} 玩家Z:{:.2f} 高度差:{:+.2f}", ground_Z, pos_z, pos_z - ground_Z), &data);
    }
}

void AnticheatMgr::ClimbHackDetection(Player* player, MovementInfo const& movementInfo, uint32 opcode, AnticheatData& data, MoveFrameCtx& ctx)
{
    if (!m_detectClimbHack)
        return;

    if (ctx.canTeleport || player->CanKnockback() ||
        ctx.IsInWater() ||
        ctx.IsFlying() ||
        ctx.IsFalling())
    {
        data.climbDebt = 0.0f;
        return;
    }

    // If the player jumped, we dont want to check for climb hack
    // This can lead to false positives for climbing game objects legit
    if (opcode == MSG_MOVE_JUMP)
        return;

    if (player->HasUnitMovementFlag(MOVEMENTFLAG_FALLING | MOVEMENTFLAG_CAN_FLY | MOVEMENTFLAG_FLYING | MOVEMENTFLAG_SWIMMING))
    {
        data.climbDebt = 0.0f;
        return;
    }

    Position const playerPos = player->GetPosition();
    float const diffz = movementInfo.pos.GetPositionZ() - playerPos.GetPositionZ();
    if (diffz <= 0.35f)
    {
        data.climbDebt = std::max(0.0f, data.climbDebt - 0.5f);
        return;
    }

    float const dist2d = movementInfo.pos.GetExactDist2d(&playerPos);
    if (diffz > 1.87f)
    {
        if (dist2d / diffz < 0.57735026919f) // 30 degrees from vertical (slope > 60 deg)
        {
            float const angleDeg = std::atan2(diffz, dist2d) * 57.29578f;
            BuildReport(player, CLIMB_HACK_REPORT, Acore::StringFormat(" 爬升:{:.2f} 水平:{:.2f} 地面Z:{:.2f} 坡度:{:.1f}°", diffz, dist2d, ctx.GetFloorZ(), angleDeg), &data);
        }
        return;
    }

    // Catch micro-step vertical wall-climbing staying under 1.87 yd per packet.
    if (dist2d < 0.5f)
    {
        float const floorZ = ctx.GetFloorZ();
        if (movementInfo.pos.GetPositionZ() > floorZ + 2.5f)
        {
            data.climbDebt += diffz;
            if (data.climbDebt >= 3.5f)
            {
                BuildReport(player, CLIMB_HACK_REPORT, Acore::StringFormat(" 小步爬升累计:{:.2f} 离地:{:.2f}", data.climbDebt, movementInfo.pos.GetPositionZ() - floorZ), &data);
                data.climbDebt = 0.0f;
            }
            return;
        }
    }
    data.climbDebt = std::max(0.0f, data.climbDebt - 0.5f);
}

void AnticheatMgr::TeleportHackDetection(Player* player, MovementInfo const& movementInfo, AnticheatData& data, MoveFrameCtx& ctx)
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

    if (ctx.HasExemptTeleportAura(m_exemptTeleportAuraIds))
        return;

    if (player->CanTeleport())
    {
        player->SetCanTeleport(false);
        return;
    }

    if (player->IsBeingTeleported())
        return;

    // Allow bounded packet-loss recovery only if player was really moving (excludes PITCH_UP/DOWN & spoofed FALLING bypass),
    // both client & server clocks elapsed, effective window <= 3.5s, distance fits real speed, and cooldown >= 10s.
    uint32 const nowMs = ctx.nowMs;
    if (lastMi.HasMovementFlag(REAL_MOVING_FLAGS) && lastMi.time != 0 && data.lastMoveServerTimeMs != 0)
    {
        int32 const clientDt = static_cast<int32>(movementInfo.time - lastMi.time);
        int32 const serverDt = static_cast<int32>(nowMs - data.lastMoveServerTimeMs);
        bool const cooldownReady = (data.lastTeleportLagExemptMs == 0 || static_cast<int32>(nowMs - data.lastTeleportLagExemptMs) >= static_cast<int32>(TELEPORT_LAG_COOLDOWN_MS));
        if (cooldownReady && clientDt > 0 && serverDt > 0)
        {
            uint32 const effectiveDtMs = std::min<uint32>(std::min<uint32>(clientDt, serverDt), TELEPORT_LAG_MAX_DT_MS);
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

    float const dist2d = std::sqrt(xDiff * xDiff + yDiff * yDiff);
    std::string tpDetail = Acore::StringFormat(" 位移xyz:{:.2f},{:.2f},{:.2f} 平面距:{:.2f}", newX - lastX, newY - lastY, newZ - lastZ, dist2d);
    if (player->duel)
    {
        Player* opponent = player->duel->Opponent;

        uint32 latency = player->GetSession()->GetLatency();
        std::string goXYZ = ".go xyz " + std::to_string(player->GetPositionX()) + " " + std::to_string(player->GetPositionY()) + " " + std::to_string(player->GetPositionZ() + 1.0f) + " " + std::to_string(player->GetMapId()) + " " + std::to_string(player->GetOrientation());
        uint32 latency2 = opponent->GetSession()->GetLatency();
        DoToAllGMs([&](Player* p)
            {
                ChatHandler chat(p->GetSession());
                chat.PSendSysMessage("{} 决斗中疑似瞬移外挂 (延迟: {}ms)，对手 {} (延迟: {}ms){}", chat.playerLink(player->GetName()), latency, chat.playerLink(opponent->GetName()), latency2, tpDetail);
            });

        LOG_INFO("anticheat.module", "AnticheatMgr:: DUEL ALERT Teleport-Hack detected player {} ({}) while dueling {} ({}) - Latency: {} ms (opp: {} ms) - IP: {} - GPS Diff X: {:.2f} Y: {:.2f} Z: {:.2f} - Cheat Flagged At: {}", player->GetName(), player->GetGUID().ToString(), opponent->GetName(), opponent->GetGUID().ToString(), latency, latency2, player->GetSession()->GetRemoteAddress().c_str(), xDiff, yDiff, zDiff, goXYZ);
        BuildReport(player, TELEPORT_HACK_REPORT, " 决斗中" + tpDetail, &data);
        return;
    }

    BuildReport(player, TELEPORT_HACK_REPORT, tpDetail, &data);
}

void AnticheatMgr::IgnoreControlHackDetection(Player* player, MovementInfo const& movementInfo, uint32 opcode, AnticheatData& data, MoveFrameCtx& ctx)
{
    if (!m_ignoreControlHack)
        return;

    if (!player->HasAuraType(SPELL_AURA_MOD_ROOT) || player->GetVehicle() || ctx.canTeleport || player->IsBeingTeleported())
    {
        data.hasRootAnchor = false;
        return;
    }

    if (data.GetLastOpcode() == MSG_MOVE_JUMP || opcode == MSG_MOVE_FALL_LAND)
        return;

    if (movementInfo.HasMovementFlag(MOVEMENTFLAG_FALLING | MOVEMENTFLAG_SWIMMING))
        return;

    // Bounded post-root grace (0.5-2.0s from AnticheatSetRootACKUpd) absorbs in-flight packets without letting spoofed high latency disable detection forever.
    if (IsGraceActive(ctx.nowMs, data.rootGraceUntil))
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
    {
        std::string rootSpellIds;
        for (AuraEffect const* eff : player->GetAuraEffectsByType(SPELL_AURA_MOD_ROOT))
        {
            if (!rootSpellIds.empty())
                rootSpellIds += ',';
            rootSpellIds += std::to_string(eff->GetId());
        }
        BuildReport(player, IGNORE_CONTROL_REPORT, Acore::StringFormat(" 锚点位移:{:.2f} 定身技能:[{}]", std::sqrt(dx * dx + dy * dy), rootSpellIds), &data);
    }
}

void AnticheatMgr::GravityHackDetection(Player* player, MovementInfo const& movementInfo, AnticheatData& data, MoveFrameCtx& ctx)
{
    if (!m_detectGravityHack || data.GetLastOpcode() != MSG_MOVE_JUMP)
        return;

    if (movementInfo.jump.zspeed >= -10.0f || player->HasUnitMovementFlag(MOVEMENTFLAG_DISABLE_GRAVITY))
        return;

    if (ctx.HasFeatherFall() || ctx.HasSafeFall())
        return;

    BuildReport(player, GRAVITY_HACK_REPORT, Acore::StringFormat(" 垂直速度zspeed:{:.2f} 状态:{}", movementInfo.jump.zspeed, FormatMovementFlags(movementInfo.flags)), &data);
}

void AnticheatMgr::WalkOnWaterHackDetection(Player* player, MovementInfo const& movementInfo, AnticheatData& data, MoveFrameCtx& ctx)
{
    if (!m_detectWaterWalkHack || !ctx.moved2d)
        return;

    bool const lastWaterWalk = data.GetLastMovementInfo().HasMovementFlag(MOVEMENTFLAG_WATERWALKING);
    bool const currWaterWalk = movementInfo.HasMovementFlag(MOVEMENTFLAG_WATERWALKING);
    bool const sustainedFlag = (lastWaterWalk && currWaterWalk);
    bool const flatNoFlag = (ctx.liquidStatus == LIQUID_MAP_WATER_WALK && !lastWaterWalk && !currWaterWalk
        && data.GetLastMovementInfo().pos.GetPositionZ() == movementInfo.pos.GetPositionZ());
    if (!sustainedFlag && !flatNoFlag)
        return;

    // Ghost, recent resurrect, flight, and water-walk/slow-fall auras exempt water-walking.
    if (data.GetLastOpcode() == MSG_DELAY_GHOST_TELEPORT || ctx.IsFlying() || ctx.HasFlightAura()
        || ctx.HasGhost() || ctx.HasWaterWalk() || ctx.HasFeatherFall() || ctx.HasSafeFall())
    {
        return;
    }

    if (sustainedFlag)
        BuildReport(player, WALK_WATER_HACK_REPORT, Acore::StringFormat(" 无光环持续水行 状态:{}", FormatMovementFlags(movementInfo.flags)), &data);
    else
        BuildReport(player, WALK_WATER_HACK_REPORT, Acore::StringFormat(" 水面平走无标志 状态:{}", FormatMovementFlags(movementInfo.flags)), &data);
}

void AnticheatMgr::ZAxisHackDetection(Player* player, MovementInfo const& movementInfo, AnticheatData& data, MoveFrameCtx& ctx)
{
    // Ordered cheapest/highest-rejection first so aura/area/terrain lookups only run on flat elevated movement.
    if (!m_detectZaxisHack || !ctx.moved2d)
        return;

    if (data.GetLastMovementInfo().pos.GetPositionZ() != movementInfo.pos.GetPositionZ())
        return;

    if (movementInfo.HasMovementFlag(MOVEMENTFLAG_CAN_FLY | MOVEMENTFLAG_FLYING | MOVEMENTFLAG_WATERWALKING))
        return;

    // Boats, docks, and game objects over water commonly report LIQUID_MAP_ABOVE_WATER.
    if (ctx.liquidStatus == LIQUID_MAP_ABOVE_WATER)
        return;

    if (!player->IsAlive() || ctx.IsInWater())
        return;

    if (ctx.HasFlightAura() || ctx.HasFeatherFall() || ctx.HasSafeFall())
        return;

    if (ctx.HasExemptFlyAura(m_exemptFlyAuraIds) || ctx.HasExemptTeleportAura(m_exemptTeleportAuraIds))
        return;

    // Exempt select 3.3.5 areas with known bridge/platform height gaps.
    switch (ctx.GetAreaId())
    {
        case 10:    // Duskwood bridge
        case 40:    // Westfall bridge
        case 321:   // Hammerfall wooden balcony
        case 495:   // Ring of Judgement
        case 721:   // Gnomeregan corridor
        case 796:   // Scarlet Monastery armory
        case 3789:  // Shadow Labyrinth boxes
        case 3847:  // Botanica Laj's platform
        case 4161:  // Wyrmrest Temple
        case 4273:  // Celestial Planetarium
            return;
        default:
            break;
    }

    float const playerZ = player->GetPositionZ();
    float const floorZ = ctx.GetFloorZ();
    if (floorZ <= INVALID_HEIGHT || playerZ < floorZ + 2.5f)
        return;

    // Second pass with GetMapHeight to catch static M2 bridges/walkways/towers missed by GetFloorZ().
    float const mapHeight = player->GetMapHeight(player->GetPositionX(), player->GetPositionY(), playerZ);
    if (mapHeight <= INVALID_HEIGHT || playerZ < mapHeight + 2.5f)
        return;

    BuildReport(player, ZAXIS_HACK_REPORT, Acore::StringFormat(" 玩家Z:{:.2f} 地面Z:{:.2f} 离地:{:.2f}", playerZ, mapHeight, playerZ - mapHeight), &data);
}

// basic detection
void AnticheatMgr::AntiSwimHackDetection(Player* player, MovementInfo const& movementInfo, uint32 opcode, AnticheatData& data, MoveFrameCtx& ctx)
{
    if (!m_antiSwimHack || opcode == MSG_MOVE_JUMP)
        return;

    if (movementInfo.HasMovementFlag(MOVEMENTFLAG_FALLING | MOVEMENTFLAG_SWIMMING))
        return;

    if (ctx.liquidStatus != LIQUID_MAP_UNDER_WATER || ctx.GetAreaId() == 2100) // Maraudon
        return;

    BuildReport(player, ANTISWIM_HACK_REPORT, Acore::StringFormat(" 水下无游泳标志 状态:{} 指令:{}", FormatMovementFlags(movementInfo.flags), FormatMoveOpcode(opcode)), &data);
}

// basic detection
void AnticheatMgr::AntiKnockBackHackDetection(Player* player, MovementInfo const& movementInfo, uint32 opcode, AnticheatData& data, MoveFrameCtx& ctx)
{
    if (!m_antiKnockBack)
        return;

    auto clearKnockback = [&]()
    {
        player->SetCanKnockback(false);
        data.knockbackGraceUntil = 0;
        data.hasKnockbackDir = false;
        data.knockbackStartedFalling = false;
    };

    // If no knockback is pending or player is rooted, clear any prior grace window and skip.
    if (!player->CanKnockback() || player->HasUnitState(UNIT_STATE_ROOT))
    {
        data.knockbackGraceUntil = 0;
        data.hasKnockbackDir = false;
        data.knockbackStartedFalling = false;
        return;
    }

    // Any real X/Y/Z displacement (> 0.01 yd) proves the client reacted to the knockback.
    constexpr float KNOCKBACK_MIN_DIST_SQ = 0.0001f;
    uint32 const nowMs = ctx.nowMs;

    // Fallback if HandlePlayerKnockback didn't initialize the window (e.g. legacy path).
    if (data.knockbackGraceUntil == 0)
    {
        if (movementInfo.pos.GetExactDistSq(data.GetLastMovementInfo().pos) > KNOCKBACK_MIN_DIST_SQ)
        {
            clearKnockback();
            return;
        }
        uint32 const latency = player->GetSession() ? player->GetSession()->GetLatency() : 0;
        uint32 const graceMs = ComputeControlGraceMs(latency);
        data.knockbackGraceUntil = nowMs + graceMs;
        if (data.knockbackGraceUntil == 0)
            data.knockbackGraceUntil = 1;
        data.knockbackStartPos = movementInfo.pos;
        data.knockbackStartedFalling = data.GetLastMovementInfo().HasMovementFlag(MOVEMENTFLAG_FALLING);
        return;
    }

    float const distSq = movementInfo.pos.GetExactDistSq(data.knockbackStartPos);
    bool const enteredFall = data.hasKnockbackDir && data.knockbackSpeedZ > 0.01f && !data.knockbackStartedFalling
        && (movementInfo.HasMovementFlag(MOVEMENTFLAG_FALLING) || opcode == MSG_MOVE_FALL_LAND);
    if (distSq > KNOCKBACK_MIN_DIST_SQ || enteredFall)
    {
        clearKnockback();
        return;
    }

    if (IsGraceActive(nowMs, data.knockbackGraceUntil))
        return;

    // Cold path: check if knockback direction is blocked by a wall/corner/object (VMap or dynamic GameObject).
    if (data.hasKnockbackDir)
    {
        if (data.knockbackSpeedXY <= 0.01f && data.knockbackSpeedZ <= 0.01f)
        {
            clearKnockback();
            return;
        }

        if (Map const* map = player->GetMap())
        {
            float const sx = movementInfo.pos.GetPositionX();
            float const sy = movementInfo.pos.GetPositionY();
            float const sz = movementInfo.pos.GetPositionZ();
            float const halfH = player->GetCollisionHeight() * 0.5f;
            bool blocked = false;
            if (data.knockbackSpeedXY > 0.01f)
            {
                constexpr float probeDist = 1.5f;
                blocked = !map->isInLineOfSight(sx, sy, sz + halfH,
                    sx + data.knockbackCos * probeDist, sy + data.knockbackSin * probeDist, sz + halfH,
                    player->GetPhaseMask(), LINEOFSIGHT_ALL_CHECKS, VMAP::ModelIgnoreFlags::Nothing);
            }
            else if (data.knockbackSpeedZ > 0.01f)
            {
                blocked = !map->isInLineOfSight(sx, sy, sz + halfH,
                    sx, sy, sz + player->GetCollisionHeight() + 0.5f,
                    player->GetPhaseMask(), LINEOFSIGHT_ALL_CHECKS, VMAP::ModelIgnoreFlags::Nothing);
            }

            if (blocked)
            {
                clearKnockback();
                return;
            }
        }
    }

    // Grace expired with no meaningful knockback displacement: report once and clear flag to avoid spam.
    float const dist = std::sqrt(distSq);
    std::string detail = data.hasKnockbackDir
        ? Acore::StringFormat(" 击退未位移 xyz:{:.2f},{:.2f},{:.2f} 位移:{:.3f} 方向:{:.2f},{:.2f}", movementInfo.pos.GetPositionX(), movementInfo.pos.GetPositionY(), movementInfo.pos.GetPositionZ(), dist, data.knockbackCos, data.knockbackSin)
        : Acore::StringFormat(" 击退未位移 xyz:{:.2f},{:.2f},{:.2f} 位移:{:.3f}", movementInfo.pos.GetPositionX(), movementInfo.pos.GetPositionY(), movementInfo.pos.GetPositionZ(), dist);
    BuildReport(player, ANTIKNOCK_BACK_HACK_REPORT, detail, &data);
    clearKnockback();
}

// basic detection
void AnticheatMgr::NoFallDamageDetection(Player* player, MovementInfo const& movementInfo, AnticheatData& data, MoveFrameCtx& ctx)
{
    if (!m_noFallDamage)
        return;

    float const zDiff = data.GetLastMovementInfo().pos.GetPositionZ() - movementInfo.pos.GetPositionZ();
    // in the Player::Handlefall 14.57f is used to calculated the damageperc formula below to 0 for fall damamge
    if (zDiff <= 14.57f || (!movementInfo.HasMovementFlag(MOVEMENTFLAG_FALLING) && !data.GetLastMovementInfo().HasMovementFlag(MOVEMENTFLAG_FALLING)))
        return;

    if (ctx.HasGhost() || ctx.HasFeatherFall() || ctx.HasSafeFall())
        return;

    if (ctx.HasWaterWalk() && ctx.liquidStatus == LIQUID_MAP_WATER_WALK && !ctx.IsFlying())
        return;

    int32 const safe_fall = player->GetTotalAuraModifier(SPELL_AURA_SAFE_FALL);
    float const damageperc = 0.018f * (zDiff - safe_fall) - 0.2426f;
    uint32 const damage = static_cast<uint32>(damageperc * player->GetMaxHealth() * sWorld->getRate(RATE_DAMAGE_FALL));
    if (damage == 0 && !player->IsImmunedToDamageOrSchool(SPELL_SCHOOL_MASK_NORMAL))
    {
        BuildReport(player, NO_FALL_DAMAGE_HACK_REPORT, Acore::StringFormat(" 落差:{:.2f} 预计伤害:{} 状态:{}", zDiff, damage, FormatMovementFlags(movementInfo.flags)), &data);
    }
}

void AnticheatMgr::BGreport(Player* player, MovementInfo const& movementInfo, AnticheatData& data)
{
    uint32 const counter = data.GetTypeReports(TELEPORT_HACK_REPORT) + 1;
    uint32 const totalReports = data.GetTotalReports() + 1;
    uint32 const alertFrequency = GetAlertFrequencyConfigFromReportType(TELEPORT_HACK_REPORT);
    if ((counter - 1) % alertFrequency == 0)
    {
        uint32 latency = player->GetSession()->GetLatency();
        std::string goXYZ = ".go xyz " + std::to_string(player->GetPositionX()) + " " + std::to_string(player->GetPositionY()) + " " + std::to_string(player->GetPositionZ() + 1.0f) + " " + std::to_string(player->GetMapId()) + " " + std::to_string(player->GetOrientation());
        LOG_INFO("anticheat.module", "AnticheatMgr:: BG Start Spot Exploit-Hack detected player {} ({}) #{} (total: {}) - Latency: {} ms - IP: {} - Cheat Flagged At: {}", player->GetName(), player->GetGUID().ToString(), counter, totalReports, latency, player->GetSession()->GetRemoteAddress().c_str(), goXYZ);
        DoToAllGMs([&](Player* p)
            {
                ChatHandler chat(p->GetSession());
                chat.PSendSysMessage("{} 命中反外挂类型 战场抢跑 第{}次(累计{}) 延迟: {}ms", chat.playerLink(player->GetName()), counter, totalReports, latency);
            });
    }

    BuildReport(player, TELEPORT_HACK_REPORT, Acore::StringFormat(" 战场抢跑 xyz:{:.1f},{:.1f},{:.1f}", movementInfo.pos.GetPositionX(), movementInfo.pos.GetPositionY(), movementInfo.pos.GetPositionZ()), &data);    // Synful-Syn: This needs a different report type.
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
            SaveReportRow("daily_players_reports", player->GetGUID().GetCounter(), data);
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
    uint32 const graceMs = ComputeControlGraceMs(latency);
    uint32 const nowMs = getMSTime();
    uint32 const newUntil = nowMs + graceMs;
    if (!IsGraceActive(nowMs, it->second.rootGraceUntil) || static_cast<int32>(newUntil - it->second.rootGraceUntil) > 0)
        it->second.rootGraceUntil = newUntil;
    it->second.hasRootAnchor = false;
}

void AnticheatMgr::HandlePlayerKnockback(Player* player, float vcos, float vsin, float speedXY, float speedZ)
{
    auto it = m_Players.find(player->GetGUID());
    if (it == m_Players.end())
        return;

    uint32 const latency = player->GetSession() ? player->GetSession()->GetLatency() : 0;
    uint32 const graceMs = ComputeControlGraceMs(latency);
    uint32 const nowMs = getMSTime();
    it->second.knockbackStartPos = player->GetPosition();
    it->second.knockbackCos = vcos;
    it->second.knockbackSin = vsin;
    it->second.knockbackSpeedXY = speedXY;
    it->second.knockbackSpeedZ = speedZ;
    it->second.knockbackStartedFalling = player->HasUnitMovementFlag(MOVEMENTFLAG_FALLING);
    it->second.hasKnockbackDir = true;
    it->second.knockbackGraceUntil = nowMs + graceMs;
    if (it->second.knockbackGraceUntil == 0)
        it->second.knockbackGraceUntil = 1;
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
    uint32 const guidLow = player->GetGUID().GetCounter();
    SaveReportRow("players_reports_status", guidLow, playerData);

    if (HasAnyReports(playerData))
        SaveReportRow("daily_players_reports", guidLow, playerData);
    return true;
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

void AnticheatMgr::BuildReport(Player* player, ReportTypes reportType, std::string const& detail, AnticheatData* dataPtr)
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
    BuildAndSendReportToIngameGameMasters(player, data, reportType, detail);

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
            std::string msg = "[反外挂] 玩家 " + player->GetName() + " 多次触发反外挂检测，已被监禁。";
            sWorldSessionMgr->SendServerMessage(SERVER_MSG_STRING, msg.c_str());
        }
        else
        {
            DoToAllGMs([&](Player* p)
                {
                    ChatHandler chat(p->GetSession());
                    chat.PSendSysMessage("{} 触发反外挂阈值，已自动监禁！", chat.playerLink(player->GetName()));
                });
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
        SavePlayerData(player);

        if (needJailFirst)
            applyJail();

        LOG_INFO("anticheat.module", "AnticheatMgr:: Reports reached assigned threshhold and counteracted by banning player {} ({}) (total: {}, ban #{}, jails: {}, kicks: {})", player->GetName(), player->GetGUID().ToString(), totalReports, banCount, jailCount, kickCount);

        std::string accountName;
        AccountMgr::GetName(player->GetSession()->GetAccountId(), accountName);
        sBan->BanAccount(accountName, "0s", "Anticheat module Auto Banned Account for Reach Cheat Threshhold", "Server");

        if (m_announceBan)
        {
            std::string msg = "[反外挂] 玩家 " + player->GetName() + " 多次触发反外挂检测，已被封禁。";
            sWorldSessionMgr->SendServerMessage(SERVER_MSG_STRING, msg.c_str());
        }
        else
        {
            DoToAllGMs([&](Player* p)
                {
                    ChatHandler chat(p->GetSession());
                    chat.PSendSysMessage("{} 触发反外挂阈值，已自动封禁账号！", chat.playerLink(player->GetName()));
                });
        }
    }
    else if (reachedJail)
    {
        if (kickEnabled)
            kickCount = std::max(kickCount, totalReports / m_reportsForKick);
        jailCount = std::max(jailCount + 1, totalReports / m_reportsForJail);

        data.SetKickCount(kickCount);
        data.SetJailCount(jailCount);
        SavePlayerData(player);

        applyJail();
    }
    else if (reachedKick)
    {
        kickCount = std::max(kickCount + 1, totalReports / m_reportsForKick);
        data.SetKickCount(kickCount);
        SavePlayerData(player);

        LOG_INFO("anticheat.module", "AnticheatMgr:: Reports reached assigned threshhold and counteracted by kicking player {} ({}) (total: {}, kick #{})", player->GetName(), player->GetGUID().ToString(), totalReports, kickCount);

        player->GetSession()->KickPlayer(true);
        if (m_announceKick)
        {
            std::string msg = "[反外挂] 玩家 " + player->GetName() + " 多次触发反外挂检测，已被踢出游戏。";
            sWorldSessionMgr->SendServerMessage(SERVER_MSG_STRING, msg.c_str());
        }
        else
        {
            DoToAllGMs([&](Player* p)
                {
                    ChatHandler chat(p->GetSession());
                    chat.PSendSysMessage("{} 触发反外挂阈值，已自动踢出！", chat.playerLink(player->GetName()));
                });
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
            SavePlayerData(plr, true);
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
    if (!guid)
    {
        for (auto& [k, data] : m_Players)
            ResetReportData(data);
        CharacterDatabase.Execute("DELETE FROM `players_reports_status`;");
        CharacterDatabase.Execute("DELETE FROM `daily_players_reports`;");
    }
    else
    {
        auto it = m_Players.find(guid);
        if (it != m_Players.end())
            ResetReportData(it->second);
        CharacterDatabase.Execute("DELETE FROM `players_reports_status` WHERE `guid` = {};", guid.GetCounter());
        CharacterDatabase.Execute("DELETE FROM `daily_players_reports` WHERE `guid` = {};", guid.GetCounter());
    }
}

void AnticheatMgr::AnticheatPurgeCommand(ChatHandler* /*handler*/)
{
    CharacterDatabase.Execute("TRUNCATE TABLE `daily_players_reports`;");
    for (auto& [k, data] : m_Players)
        ResetReportData(data);
}

//读取配置文件中的免疫法术ID列表，并解析为整数ID存储在对应的向量中
void AnticheatMgr::LoadConfig()
{
    m_enabled = sConfigMgr->GetOption<bool>("Anticheat.Enabled", false);
    m_enabledOnGmAccounts = sConfigMgr->GetOption<bool>("Anticheat.EnabledOnGmAccounts", false);
    m_loginMessage = sConfigMgr->GetOption<bool>("Anticheat.LoginMessage", true);
    m_saveReportsTime = sConfigMgr->GetOption<uint32>("Anticheat.SaveReportsTime", 601);
    m_detectSpeedHack = sConfigMgr->GetOption<bool>("Anticheat.DetectSpeedHack", true);
    m_detectFlyHack = sConfigMgr->GetOption<bool>("Anticheat.DetectFlyHack", true);
    m_stricterFlyHackCheck = sConfigMgr->GetOption<bool>("Anticheat.StricterFlyHackCheck", false);
    m_detectJumpHack = sConfigMgr->GetOption<bool>("Anticheat.DetectJumpHack", true);
    m_stricterDetectJumpHack = sConfigMgr->GetOption<bool>("Anticheat.StricterDetectJumpHack", false);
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

    float const tolerancePct = std::max(0.0f, sConfigMgr->GetOption<float>("Anticheat.SpeedLimitTolerance", 4.0f));
    m_speedAllowedMultiplier = 1.0f + tolerancePct * 0.01f;

    m_reportsForKick = sConfigMgr->GetOption<uint32>("Anticheat.ReportsForKick", 30);
    m_announceKick = sConfigMgr->GetOption<bool>("Anticheat.AnnounceKick", true);
    m_reportsForJail = sConfigMgr->GetOption<uint32>("Anticheat.ReportsForJail", 50);
    m_announceJail = sConfigMgr->GetOption<bool>("Anticheat.AnnounceJail", true);
    m_reportsForBan = sConfigMgr->GetOption<uint32>("Anticheat.ReportsForBan", 70);
    m_announceBan = sConfigMgr->GetOption<bool>("Anticheat.AnnounceBan", true);
    m_alertBroadcastAll = sConfigMgr->GetOption<bool>("Anticheat.AlertBroadcastAll", false);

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
