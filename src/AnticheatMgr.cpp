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
#include "AccountMgr.h"
#include "BanMgr.h"
#include "Battleground.h"
#include "Chat.h"
#include "Configuration/Config.h"
#include "DatabaseEnv.h"
#include "GameObject.h"
#include "GameTime.h"
#include "Log.h"
#include "MoveSpline.h"
#include "ObjectAccessor.h"
#include "Player.h"
#include "SpellAuras.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "StringFormat.h"
#include "Transport.h"
#include "WorldSessionMgr.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <sstream>

namespace
{
    // Compile-time grace windows (adjust before compiling; zero runtime config overhead).
    constexpr uint32 SPEED_GRACE_MIN_MS          = 1500u;
    constexpr uint32 SPEED_GRACE_MAX_LATENCY_MS  = 2000u;
    constexpr uint32 CONTROL_GRACE_MIN_MS        = 500u;
    constexpr uint32 CONTROL_GRACE_MAX_MS        = 3000u;
    constexpr uint32 TELEPORT_LAG_MAX_DT_MS      = 3500u;
    constexpr uint32 TELEPORT_LAG_COOLDOWN_MS    = 10000u;
    constexpr uint32 IMPULSE_TAIL_MS             = 350u;
    constexpr uint32 IMPULSE_MIN_MS              = 1800u;
    constexpr uint32 IMPULSE_MAX_MS              = 6000u;
    constexpr float  WOW_GRAVITY                 = 19.2911f;
    constexpr float  KNOCKBACK_MIN_DIST_SQ       = 0.0001f; // > 0.01 yd on XYZ proves client reacted
    constexpr float  CLIMB_TAN_THRESHOLD         = 1.19175f; // tan(50 deg)
    constexpr uint32 REAL_MOVING_FLAGS           = MOVEMENTFLAG_FORWARD | MOVEMENTFLAG_BACKWARD | MOVEMENTFLAG_STRAFE_LEFT | MOVEMENTFLAG_STRAFE_RIGHT | MOVEMENTFLAG_ASCENDING | MOVEMENTFLAG_DESCENDING;
    constexpr uint32 AUTH_FLAG_MASK              = MOVEMENTFLAG_CAN_FLY | MOVEMENTFLAG_DISABLE_GRAVITY | MOVEMENTFLAG_FALLING_SLOW | MOVEMENTFLAG_HOVER | MOVEMENTFLAG_WATERWALKING | MOVEMENTFLAG_ROOT;

    constexpr uint32 JAIL_MAP_ID                 = 1u;
    constexpr uint32 JAIL_AREA_ID                = 876u;
    constexpr float  JAIL_X                      = 16227.80f;
    constexpr float  JAIL_Y                      = 16403.01f;
    constexpr float  JAIL_Z                      = -64.38f;
    constexpr float  JAIL_O                      = 3.51117f;

    // 服务端专用隐藏标记（定义于 world.spell_dbc，免客户端补丁、可移动、仅命令/脚本可移除）
    enum Spells : uint32
    {
        JAIL_AURA                  = 99001, // 反外挂永久监禁标记
        GHOST_AURA                 = 8326
    };

    inline uint32 ComputeSpeedGraceMs(uint32 latencyMs)
    {
        return std::max(SPEED_GRACE_MIN_MS, std::min(latencyMs, SPEED_GRACE_MAX_LATENCY_MS) * 2u + 500u);
    }

    inline uint32 ComputeControlGraceMs(uint32 latencyMs)
    {
        return std::clamp(latencyMs * 2u + 300u, CONTROL_GRACE_MIN_MS, CONTROL_GRACE_MAX_MS);
    }

    // 使用有符号差值判断毫秒宽限期，防止 getMSTime() 约 49.7 天回绕时失效
    inline bool IsGraceActive(uint32 nowMs, uint32 untilMs)
    {
        return untilMs != 0 && static_cast<int32>(untilMs - nowMs) > 0;
    }

    // 仅在“新截止时间更晚”时延长宽限，避免短宽限覆盖已有的长宽限
    inline void ExtendGrace(uint32& targetUntil, uint32 nowMs, uint32 durationMs)
    {
        uint32 newUntil = nowMs + durationMs;
        if (newUntil == 0)
            newUntil = 1; // 0 用作“无宽限”哨兵
        if (!IsGraceActive(nowMs, targetUntil) || static_cast<int32>(newUntil - targetUntil) > 0)
            targetUntil = newUntil;
    }

    inline void ExtendSpeedGrace(AnticheatData& data, float rate, uint32 nowMs, uint32 durationMs)
    {
        if (rate <= 0.0f)
            return;
        data.speedGraceRate = IsGraceActive(nowMs, data.speedGraceUntil) ? std::max(data.speedGraceRate, rate) : rate;
        ExtendGrace(data.speedGraceUntil, nowMs, durationMs);
    }

    inline int FlagToIndex(uint32 moveFlag)
    {
        switch (moveFlag)
        {
            case MOVEMENTFLAG_CAN_FLY:         return 0;
            case MOVEMENTFLAG_DISABLE_GRAVITY: return 1;
            case MOVEMENTFLAG_FALLING_SLOW:    return 2;
            case MOVEMENTFLAG_HOVER:           return 3;
            case MOVEMENTFLAG_WATERWALKING:    return 4;
            case MOVEMENTFLAG_ROOT:            return 5;
            default:                           return -1;
        }
    }

    inline UnitMoveType ResolveMoveTypeFromFlags(uint32 flags)
    {
        if (flags & (MOVEMENTFLAG_FLYING | MOVEMENTFLAG_CAN_FLY))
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
            case MOVE_RUN:    return opcode == CMSG_FORCE_RUN_SPEED_CHANGE_ACK || opcode == CMSG_FORCE_RUN_BACK_SPEED_CHANGE_ACK;
            case MOVE_WALK:   return opcode == CMSG_FORCE_WALK_SPEED_CHANGE_ACK;
            case MOVE_SWIM:   return opcode == CMSG_FORCE_SWIM_SPEED_CHANGE_ACK || opcode == CMSG_FORCE_SWIM_BACK_SPEED_CHANGE_ACK;
            case MOVE_FLIGHT: return opcode == CMSG_FORCE_FLIGHT_SPEED_CHANGE_ACK || opcode == CMSG_FORCE_FLIGHT_BACK_SPEED_CHANGE_ACK;
            default:          return false;
        }
    }

    inline bool HasAnyFlightAura(Player const* player)
    {
        return player->HasAuraType(SPELL_AURA_FLY)
            || player->HasAuraType(SPELL_AURA_MOD_INCREASE_FLIGHT_SPEED)
            || player->HasAuraType(SPELL_AURA_MOD_INCREASE_MOUNTED_FLIGHT_SPEED)
            || player->HasAuraType(SPELL_AURA_MOD_FLIGHT_SPEED_ALWAYS)
            || player->HasAuraType(SPELL_AURA_MOD_MOUNTED_FLIGHT_SPEED_ALWAYS);
    }

    inline bool TryGetValidGroundZ(float z, float& out)
    {
        if (z <= INVALID_HEIGHT)
            return false;
        out = z;
        return true;
    }

    inline char const* GetMoveTypeName(UnitMoveType moveType)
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

    inline std::string FormatMovementFlags(uint32 flags)
    {
        if (flags == 0)
            return "无";
        struct FlagEntry { uint32 bit; char const* name; };
        static constexpr FlagEntry table[] = {
            { MOVEMENTFLAG_FORWARD,         "前" },
            { MOVEMENTFLAG_BACKWARD,        "后" },
            { MOVEMENTFLAG_STRAFE_LEFT,     "左平移" },
            { MOVEMENTFLAG_STRAFE_RIGHT,    "右平移" },
            { MOVEMENTFLAG_LEFT,            "左转" },
            { MOVEMENTFLAG_RIGHT,           "右转" },
            { MOVEMENTFLAG_WALKING,         "步行" },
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
            { MOVEMENTFLAG_HOVER,           "漂浮" },
            { MOVEMENTFLAG_DISABLE_GRAVITY, "无重力" },
            { MOVEMENTFLAG_ONTRANSPORT,     "乘载" }
        };
        std::string out;
        for (auto const& e : table)
        {
            if (flags & e.bit)
            {
                if (!out.empty())
                    out += '+';
                out += e.name;
            }
        }
        return out.empty() ? Acore::StringFormat("0x{:X}", flags) : out;
    }

    inline std::string FormatMoveOpcode(uint32 opcode)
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
            case CMSG_MOVE_SET_FLY:                    return "切换飞行";
            case CMSG_FORCE_RUN_SPEED_CHANGE_ACK:      return "跑速确认";
            case CMSG_FORCE_WALK_SPEED_CHANGE_ACK:     return "走速确认";
            case CMSG_FORCE_RUN_BACK_SPEED_CHANGE_ACK: return "后退速确认";
            case CMSG_FORCE_SWIM_SPEED_CHANGE_ACK:     return "游速确认";
            case CMSG_FORCE_SWIM_BACK_SPEED_CHANGE_ACK:return "游退速确认";
            case CMSG_FORCE_FLIGHT_SPEED_CHANGE_ACK:   return "飞速确认";
            case CMSG_FORCE_FLIGHT_BACK_SPEED_CHANGE_ACK:return "飞退速确认";
            case CMSG_FORCE_MOVE_ROOT_ACK:             return "定身确认";
            case CMSG_FORCE_MOVE_UNROOT_ACK:           return "解定确认";
            default:                                   return Acore::StringFormat("0x{:X}", opcode);
        }
    }

    bool HasAnyReports(AnticheatData const& data)
    {
        return data.GetTotalReports() > 0 || data.GetKickCount() > 0 || data.GetJailCount() > 0 || data.GetBanCount() > 0;
    }

    float ComputeAverage(AnticheatData const& d, uint32 nowSec)
    {
        if (d.GetTotalReports() == 0 || d.GetCreationTime() == 0 || nowSec <= d.GetCreationTime())
            return 0.0f;
        return static_cast<float>(d.GetTotalReports()) / static_cast<float>(nowSec - d.GetCreationTime());
    }

    // 按增量累加写入 DB，确保重启/定时清零内存计数后历史累计永不丢失（首次违规时间仅在建行时写入）
    bool FlushReportDelta(uint32 guidLow, AnticheatData& d)
    {
        if (!d.HasPendingReports())
            return false;

        CharacterDatabase.Execute(
            "INSERT INTO `模块_反外挂` (`guid`,`首次违规时间`,`总违规次数`,`运动异常次数`,`状态异常次数`,"
            "`防击退次数`,`地形异常次数`,`踢出次数`,`监禁次数`,`封禁次数`) "
            "VALUES ({},{},{},{},{},{},{},{},{},{}) "
            "ON DUPLICATE KEY UPDATE "
            "`总违规次数`=`总违规次数`+VALUES(`总违规次数`),"
            "`运动异常次数`=`运动异常次数`+VALUES(`运动异常次数`),"
            "`状态异常次数`=`状态异常次数`+VALUES(`状态异常次数`),"
            "`防击退次数`=`防击退次数`+VALUES(`防击退次数`),"
            "`地形异常次数`=`地形异常次数`+VALUES(`地形异常次数`),"
            "`踢出次数`=`踢出次数`+VALUES(`踢出次数`),"
            "`监禁次数`=`监禁次数`+VALUES(`监禁次数`),"
            "`封禁次数`=`封禁次数`+VALUES(`封禁次数`);",
            guidLow, d.GetCreationTime(), d.pendingTotal,
            d.pendingType[REPORT_MOVEMENT], d.pendingType[REPORT_AUTHORITY],
            d.pendingType[REPORT_KNOCKBACK], d.pendingType[REPORT_TERRAIN],
            d.pendingKick, d.pendingJail, d.pendingBan);

        d.ClearPending();
        return true;
    }

    void ResetReportData(AnticheatData& data)
    {
        data.SetTotalReports(0);
        data.SetCreationTime(0);
        data.SetKickCount(0);
        data.SetJailCount(0);
        data.SetBanCount(0);
        data.ClearPending();
        for (uint8 i = 0; i < MAX_REPORT_TYPES; ++i)
        {
            data.SetTempReports(0, i);
            data.SetTempReportsTimer(0, i);
            data.SetTypeReports(i, 0);
        }
    }
    template <typename Fn>
    void DoToAllGMs(bool broadcastAll, Fn&& exec)
    {
        for (auto const& [id, session] : sWorldSessionMgr->GetAllSessions())
            if (Player* p = session->GetPlayer())
                if (p->IsInWorld() && (broadcastAll || !AccountMgr::IsPlayerAccount(p->GetSession()->GetSecurity())))
                    exec(p);
    }

    void ParseSpellIds(std::string const& configStr, std::vector<uint32>& idList)
    {
        idList.clear();
        if (configStr.empty())
            return;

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
}

void AnticheatMgr::SyncExpectedMoveFlags(Player* player, AnticheatData& data)
{
    uint32 flags = 0;
    if (player->IsFreeFlying() || HasAnyFlightAura(player))
        flags |= MOVEMENTFLAG_CAN_FLY;
    if (player->HasAuraType(SPELL_AURA_FEATHER_FALL))
        flags |= MOVEMENTFLAG_FALLING_SLOW;
    if (player->HasAuraType(SPELL_AURA_WATER_WALK) || player->HasAura(GHOST_AURA))
        flags |= MOVEMENTFLAG_WATERWALKING;
    if (player->HasAuraType(SPELL_AURA_HOVER))
        flags |= MOVEMENTFLAG_HOVER;
    if (player->HasUnitState(UNIT_STATE_ROOT))
        flags |= MOVEMENTFLAG_ROOT;

    data.expectedMoveFlags = flags;
    data.moveFlagsSynced = true;
}

bool AnticheatMgr::IsOnValidTransport(Player* player, MovementInfo const& movementInfo) const
{
    // 不仅核对载具 GUID 是否真实存在，还用本包坐标限制距载具 <= 100 码，
    // 防止隔空伪造飞艇/船 GUID，或保留乘客标志带着 GetTransport() 强行飞离船体绕过检测。
    constexpr float MAX_TRANSPORT_DIST_SQ = 100.0f * 100.0f;
    if (Transport* transport = player->GetTransport())
        return movementInfo.pos.GetExactDist2dSq(transport->GetPositionX(), transport->GetPositionY()) <= MAX_TRANSPORT_DIST_SQ;

    if (!movementInfo.HasMovementFlag(MOVEMENTFLAG_ONTRANSPORT) || movementInfo.transport.guid.IsEmpty())
        return false;

    Map* map = player->GetMap();
    if (!map)
        return false;

    if (Transport* transport = map->GetTransport(movementInfo.transport.guid))
        return movementInfo.pos.GetExactDist2dSq(transport->GetPositionX(), transport->GetPositionY()) <= MAX_TRANSPORT_DIST_SQ;

    if (GameObject* go = map->GetGameObject(movementInfo.transport.guid))
        return go->GetGoType() == GAMEOBJECT_TYPE_TRANSPORT
            && movementInfo.pos.GetExactDist2dSq(go->GetPositionX(), go->GetPositionY()) <= MAX_TRANSPORT_DIST_SQ;

    return false;
}

bool AnticheatMgr::HasAnyExemptAura(Player* player) const
{
    for (uint32 spellId : m_exemptAuraIds)
        if (player->HasAura(spellId))
            return true;
    return false;
}

void AnticheatMgr::StartHackDetection(Player* player, MovementInfo const& movementInfo, uint32 opcode)
{
    if (!m_enabled || player->IsGameMaster())
        return;

    AnticheatData& data = m_Players[player->GetGUID()];
    uint32 const nowMs = getMSTime();
    uint32 const mapId = player->GetMapId();

    // 第 0 层：服务端托管运动/载具/飞行点/控制权转移/被魅惑/样条强制移动/施法豁免快退
    if (data.skipNextCheck || player->GetVehicle() || player->IsInFlight() || player->IsCharmed() || player->m_mover != player
        || (player->movespline && !player->movespline->Finalized())
        || IsOnValidTransport(player, movementInfo))
    {
        data.skipNextCheck = false;
        data.ResetSpeedBase();
        data.lastMoveServerTimeMs = nowMs;
        data.SetLastInformations(movementInfo, opcode, mapId);
        return;
    }

    if (!data.moveFlagsSynced)
        SyncExpectedMoveFlags(player, data);

    if (data.GetLastMapId() != mapId)
    {
        if (player->GetExactDistSq(data.GetLastMovementInfo().pos) > 1.0f)
            data.ResetSpeedBase();
        data.SetPosition(player->GetPositionX(), player->GetPositionY(), player->GetPositionZ(), player->GetOrientation(), mapId);
    }

    bool const canTeleport = player->CanTeleport();
    LiquidStatus const liquidStatus = player->GetLiquidData().Status;

    // Layer 1A: Kinematics envelope (Speed + Teleport + Climb + Double Jump + BGStart)
    if (m_detectMovement)
    {
        CheckMovement(player, movementInfo, opcode, data, nowMs, canTeleport, liquidStatus);
        if (Battleground* bg = player->GetBattleground())
            if (bg->GetStatus() == STATUS_WAIT_JOIN)
                CheckBGStart(player, movementInfo, data);
    }
    else if (canTeleport)
    {
        player->SetCanTeleport(false);
    }

    // Layer 1B: Server-authority capability flag consistency (Fly + Gravity + WaterWalk + Root + AntiSwim)
    if (m_detectAuthority)
        CheckAuthority(player, movementInfo, opcode, data, nowMs, canTeleport, liquidStatus);

    // Layer 1C: Knockback reaction check (requires CanKnockback() from KnockbackFrom, not JumpTo)
    if (m_detectKnockback)
        CheckKnockback(player, movementInfo, opcode, data, nowMs);

    // Layer 2: Cold-path terrain & fall checks (ZAxis + TeleportPlane + NoFallDamage)
    if (m_detectTerrain)
        CheckTerrain(player, movementInfo, opcode, data, canTeleport, liquidStatus);

    data.lastMoveServerTimeMs = nowMs;
    data.SetLastInformations(movementInfo, opcode, mapId);
}

void AnticheatMgr::CheckMovement(Player* player, MovementInfo const& movementInfo, uint32 opcode, AnticheatData& data, uint32 nowMs, bool canTeleport, LiquidStatus liquidStatus)
{
    uint32 const mapId = player->GetMapId();

    // 服务端传送 / 换图 / 外部施法宽限：仅重置基线后快速返回
    if (canTeleport || player->IsBeingTeleported() || !data.hasSpeedBase || data.speedBaseMapId != mapId
        || IsGraceActive(nowMs, data.externalSpeedGraceUntil))
    {
        if (canTeleport)
            player->SetCanTeleport(false);
        data.ResetSpeedBase();
        data.SetSpeedBase(movementInfo.pos, movementInfo.time, mapId);
        return;
    }

    uint32 const latencyMs = player->GetSession() ? player->GetSession()->GetLatency() : 0;

    UnitMoveType const moveType = ResolveMoveTypeFromFlags(movementInfo.flags);
    float const currentSpeed = player->GetSpeed(moveType);

    // Latch previous higher speed on downgrade or mode switch (dismount / snare / flight->run).
    if (moveType == data.lastSpeedMoveType)
    {
        if (currentSpeed + 0.05f < data.lastSpeedModeRate)
            ExtendSpeedGrace(data, data.lastSpeedModeRate, nowMs, ComputeSpeedGraceMs(latencyMs));
    }
    else if (data.lastSpeedModeRate > currentSpeed + 0.05f)
    {
        // 切换移动模式降速（如飞行入水、进屋强制解除鸟形态、跑步切走路）同样使用随延迟缩放的宽限（ACK 到达后会自动收紧到 +250ms）
        ExtendSpeedGrace(data, data.lastSpeedModeRate, nowMs, ComputeSpeedGraceMs(latencyMs));
    }

    float allowedSpeed = currentSpeed;
    if (IsGraceActive(nowMs, data.speedGraceUntil))
        allowedSpeed = std::max(allowedSpeed, data.speedGraceRate);
    else
        data.speedGraceRate = 0.0f;

    bool const isFalling = movementInfo.HasMovementFlag(MOVEMENTFLAG_FALLING | MOVEMENTFLAG_FALLING_FAR);
    bool const isJump = (opcode == MSG_MOVE_JUMP);
    bool const isFallLand = (opcode == MSG_MOVE_FALL_LAND);

    // Airborne horizontal inertia (e.g. jump on mount, dismount mid-air).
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

    // 服务端下发的物理冲量信封（KnockbackFrom / JumpTo / Pull / Jump）：
    // 把本帧允许速度抬高到真实 speedXY（并非关闭检测，超速仍会命中），落地后再按尾窗快速收回；
    // 若击飞/拉拽坠入深渊导致实际滞空超平地估算，只要仍在下落且距起飞未超 10s 硬上限，继续保留信封。
    bool const impulseStillFalling = data.impulseActive && isFalling && static_cast<int32>(nowMs - data.impulseStartMs) >= 0 && (nowMs - data.impulseStartMs) < 10000u;
    bool const impulseActive = data.impulseActive && (IsGraceActive(nowMs, data.impulseUntil) || impulseStillFalling);
    if (impulseActive)
        allowedSpeed = std::max(allowedSpeed, data.impulseSpeedXY);
    else if (data.impulseActive && !player->CanKnockback())
        data.ClearImpulse();

    auto finalizeFrame = [&]()
    {
        // 复用 AZ 的 m_forced_speed_changes 计数：匹配速度确认包到达后，快速收紧降速宽限尾窗
        if (IsSpeedAckForType(opcode, moveType) && player->m_forced_speed_changes[moveType] <= 1 && IsGraceActive(nowMs, data.speedGraceUntil))
        {
            uint32 const tail = nowMs + 250u;
            if (static_cast<int32>(data.speedGraceUntil - tail) > 0)
                data.speedGraceUntil = tail;
        }

        // 落地帧本身先用完整 speedXY 通过校验，然后再把冲量截止时间收紧为 +350ms 尾窗；
        // 对纯水平击退（speedZ == 0）不做 300ms 提前收紧，避免滑行途中被误报。
        if (impulseActive && (isFallLand || (data.impulseSpeedZ > 0.01f && !isFalling && !isJump && (nowMs - data.impulseStartMs) >= 300u + latencyMs)))
        {
            uint32 const tail = nowMs + IMPULSE_TAIL_MS;
            if (static_cast<int32>(data.impulseUntil - tail) > 0)
                data.impulseUntil = tail;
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

    // 单包大位移(>50码)瞬移检测：允许有界丢包恢复，但必须同时满足：
    // 上一帧处于真实移动中、客户端/服务端双时钟同时推进且封顶 3.5s、10s 冷却、距离不超过合法速度可达范围，防止拦截器滥用。
    MovementInfo const& lastMi = data.GetLastMovementInfo();
    float const xDiff = std::fabs(lastMi.pos.GetPositionX() - movementInfo.pos.GetPositionX());
    float const yDiff = std::fabs(lastMi.pos.GetPositionY() - movementInfo.pos.GetPositionY());
    if (xDiff > 50.0f || yDiff > 50.0f)
    {
        bool lagRecovered = false;
        if (lastMi.HasMovementFlag(REAL_MOVING_FLAGS) && lastMi.time != 0 && data.lastMoveServerTimeMs != 0)
        {
            int32 const clientDt = static_cast<int32>(movementInfo.time - lastMi.time);
            int32 const serverDt = static_cast<int32>(nowMs - data.lastMoveServerTimeMs);
            bool const cdReady = (data.lastTeleportLagExemptMs == 0 || static_cast<int32>(nowMs - data.lastTeleportLagExemptMs) >= static_cast<int32>(TELEPORT_LAG_COOLDOWN_MS));
            if (cdReady && clientDt > 0 && serverDt > 0)
            {
                float const dtSec = static_cast<float>(std::min<uint32>(std::min<uint32>(clientDt, serverDt), TELEPORT_LAG_MAX_DT_MS)) * 0.001f;
                float const maxReach = allowedSpeed * m_speedAllowedMultiplier * dtSec + 4.0f;
                if ((xDiff * xDiff + yDiff * yDiff) <= maxReach * maxReach)
                {
                    data.lastTeleportLagExemptMs = nowMs;
                    lagRecovered = true;
                }
            }
        }

        if (!lagRecovered)
        {
            if (HasAnyExemptAura(player))
            {
                data.ResetSpeedBase();
                data.SetSpeedBase(movementInfo.pos, movementInfo.time, mapId);
                finalizeFrame();
                return;
            }
            float const dist2d = std::sqrt(xDiff * xDiff + yDiff * yDiff);
            std::string detail = Acore::StringFormat(" 位移xyz:{:.2f},{:.2f},{:.2f} 平面距:{:.2f}",
                movementInfo.pos.GetPositionX() - lastMi.pos.GetPositionX(),
                movementInfo.pos.GetPositionY() - lastMi.pos.GetPositionY(),
                movementInfo.pos.GetPositionZ() - lastMi.pos.GetPositionZ(),
                dist2d);
            if (player->duel && player->duel->Opponent)
                detail = " 决斗中" + detail;
            BuildReport(player, REPORT_MOVEMENT, "瞬移", detail, true, &data);
            data.SetSpeedBase(movementInfo.pos, movementInfo.time, mapId);
            finalizeFrame();
            return;
        }
    }

    // --- 2. Double jump check ---
    if (data.GetLastOpcode() == MSG_MOVE_JUMP && isJump
        && !movementInfo.HasMovementFlag(MOVEMENTFLAG_SWIMMING | MOVEMENTFLAG_CAN_FLY | MOVEMENTFLAG_FLYING)
        && liquidStatus == LIQUID_MAP_NO_WATER && !impulseActive && !(data.expectedMoveFlags & MOVEMENTFLAG_CAN_FLY))
    {
        BuildReport(player, REPORT_MOVEMENT, "跳跃", Acore::StringFormat(" 连续跳跃 指令:{}", FormatMoveOpcode(opcode)), true, &data);
    }

    // --- 3. Climb check (steep ground slope without jump/fall/impulse/flight) ---
    if (!impulseActive && !isJump && !isFalling && liquidStatus == LIQUID_MAP_NO_WATER
        && !(movementInfo.flags & (MOVEMENTFLAG_CAN_FLY | MOVEMENTFLAG_FLYING | MOVEMENTFLAG_SWIMMING | MOVEMENTFLAG_FALLING)))
    {
        float const dz = movementInfo.pos.GetPositionZ() - lastMi.pos.GetPositionZ();
        if (dz > 0.2f)
        {
            float const dist2d = movementInfo.pos.GetExactDist2d(lastMi.pos);
            if (dist2d > 0.001f && dz > dist2d * CLIMB_TAN_THRESHOLD)
            {
                data.climbDebt += dz;
                if (data.climbDebt >= 3.5f)
                {
                    float const angleDeg = std::atan2(dz, dist2d) * (180.0f / static_cast<float>(M_PI));
                    BuildReport(player, REPORT_MOVEMENT, "爬墙", Acore::StringFormat(" 爬升:{:.2f} 水平:{:.2f} 坡度:{:.1f}°", dz, dist2d, angleDeg), false, &data);
                    data.climbDebt = 0.0f;
                }
            }
            else
            {
                data.climbDebt = std::max(0.0f, data.climbDebt - 0.5f);
            }
        }
        else if (data.climbDebt > 0.0f)
        {
            data.climbDebt = std::max(0.0f, data.climbDebt - 0.5f);
        }
    }
    else
    {
        data.climbDebt = 0.0f;
    }

    // --- 4. 速度包络检测 ---
    int32 const signedDt = static_cast<int32>(movementInfo.time - data.speedBaseTime);
    if (signedDt < 0)
    {
        // 防止外挂伪造客户端时间回退来免费重置基线：3 秒内回退达 3 次即计为加速异常
        if (data.timeRollbackWindowMs == 0 || static_cast<int32>(nowMs - data.timeRollbackWindowMs) >= 3000)
        {
            data.timeRollbackWindowMs = nowMs;
            data.timeRollbackCount = 1;
        }
        else if (++data.timeRollbackCount >= 3)
        {
            data.timeRollbackCount = 0;
            BuildReport(player, REPORT_MOVEMENT, "加速", Acore::StringFormat(" 时钟异常回退 差:{}ms 状态:{} 指令:{}", signedDt, FormatMovementFlags(movementInfo.flags), FormatMoveOpcode(opcode)), false, &data);
        }
        data.SetSpeedBase(movementInfo.pos, movementInfo.time, mapId);
        finalizeFrame();
        return;
    }

    uint32 const timeDiff = static_cast<uint32>(signedDt);
    bool const use3D = (moveType == MOVE_FLIGHT || moveType == MOVE_SWIM);
    float const distSq = use3D ? movementInfo.pos.GetExactDistSq(data.speedBasePos) : movementInfo.pos.GetExactDist2dSq(data.speedBasePos);

    // 零位移快速路径（免开方）：奔跑中途的原地心跳/转向包不能推进 speedBaseTime，
    // 否则会把时间差截半，导致实际 7 码/秒被误算成 14 码/秒；仅静止时才衰减超速债务，防交替发开始移动包刷清债务。
    if (distSq < 0.0001f)
    {
        bool const isMoving = movementInfo.HasMovementFlag(MOVEMENTFLAG_MASK_MOVING);
        bool const isStartMove = (opcode == MSG_MOVE_START_FORWARD || opcode == MSG_MOVE_START_BACKWARD
            || opcode == MSG_MOVE_START_STRAFE_LEFT || opcode == MSG_MOVE_START_STRAFE_RIGHT
            || opcode == MSG_MOVE_START_ASCEND || opcode == MSG_MOVE_START_DESCEND);
        if (!isMoving || isStartMove)
        {
            data.SetSpeedBase(movementInfo.pos, movementInfo.time, mapId);
            if (!isMoving && data.overspeedDebt > 0.0f && timeDiff > 0)
                data.overspeedDebt = std::max(0.0f, data.overspeedDebt - 1.5f * (static_cast<float>(timeDiff) * 0.001f));
        }
        finalizeFrame();
        return;
    }

    // 合并超短时间包（<200ms 且位移 <12 码），平滑高帧率抖动尖峰
    if (timeDiff == 0 || (timeDiff < 200u && distSq < 144.0f))
    {
        finalizeFrame();
        return;
    }

    float const dist = std::sqrt(distSq);
    float const dtSec = static_cast<float>(timeDiff) * 0.001f;
    float const clientSpeedRate = dist / dtSec;
    data.SetSpeedBase(movementInfo.pos, movementInfo.time, mapId);

    // 服务端限速为 0（定身/切飞行高延迟竞态）时跳过速度债务累积，避免挪 0.8 码误报加速；无视定身由 CheckAuthority 负责
    if (allowedSpeed <= 0.01f)
    {
        finalizeFrame();
        return;
    }

    float const maxAllowedDist = allowedSpeed * m_speedAllowedMultiplier * dtSec;
    float const excess = dist - maxAllowedDist;
    if (excess > 0.0f)
        data.overspeedDebt = std::min(4.0f, data.overspeedDebt + excess);
    else if (data.overspeedDebt > 0.0f)
        data.overspeedDebt = std::max(0.0f, data.overspeedDebt - 1.5f * dtSec);

    if (excess > 0.0f && data.overspeedDebt >= 2.0f)
    {
        if (HasAnyExemptAura(player))
        {
            data.ResetSpeedBase();
            data.SetSpeedBase(movementInfo.pos, movementInfo.time, mapId);
            finalizeFrame();
            return;
        }
        BuildReport(player, REPORT_MOVEMENT, "加速",
            Acore::StringFormat(" 限速:{:.2f} 实测:{:.2f} [{}:{}ms 距:{:.2f} 超:{:.2f} 状态:{} 指令:{}]",
                allowedSpeed, clientSpeedRate, GetMoveTypeName(moveType), timeDiff, dist, data.overspeedDebt,
                FormatMovementFlags(movementInfo.flags), FormatMoveOpcode(opcode)),
            false, &data);
    }

    finalizeFrame();
}

void AnticheatMgr::CheckAuthority(Player* player, MovementInfo const& movementInfo, uint32 opcode, AnticheatData& data, uint32 nowMs, bool canTeleport, LiquidStatus liquidStatus)
{
    uint32 const flags = movementInfo.flags;
    uint32 const expected = data.expectedMoveFlags;

    // 1. Flight flag consistency (CAN_FLY or active FLYING must match server expectation or grace)
    if ((flags & (MOVEMENTFLAG_CAN_FLY | MOVEMENTFLAG_FLYING)) && !(expected & MOVEMENTFLAG_CAN_FLY) && !IsGraceActive(nowMs, data.flagGraceUntil[0]))
    {
        if (player->IsFreeFlying() || HasAnyFlightAura(player))
            data.expectedMoveFlags |= MOVEMENTFLAG_CAN_FLY;
        else if (!HasAnyExemptAura(player))
            BuildReport(player, REPORT_AUTHORITY, "飞行", Acore::StringFormat(" 未授权飞行 状态:{}", FormatMovementFlags(flags)), false, &data);
    }

    // 2. Disable gravity / slow-fall / hover flag consistency (blocks real no-fall-damage flag spoofing)
    if ((flags & MOVEMENTFLAG_DISABLE_GRAVITY) && !(expected & MOVEMENTFLAG_DISABLE_GRAVITY) && !IsGraceActive(nowMs, data.flagGraceUntil[1]))
    {
        if (!player->IsAlive() || player->HasAuraType(SPELL_AURA_GHOST) || HasAnyFlightAura(player))
            data.expectedMoveFlags |= MOVEMENTFLAG_DISABLE_GRAVITY;
        else
            BuildReport(player, REPORT_AUTHORITY, "重力", Acore::StringFormat(" 未授权无重力 状态:{}", FormatMovementFlags(flags)), true, &data);
    }
    if ((flags & MOVEMENTFLAG_FALLING_SLOW) && !(expected & MOVEMENTFLAG_FALLING_SLOW) && !IsGraceActive(nowMs, data.flagGraceUntil[2]))
    {
        if (player->HasAuraType(SPELL_AURA_FEATHER_FALL))
            data.expectedMoveFlags |= MOVEMENTFLAG_FALLING_SLOW;
        else
            BuildReport(player, REPORT_AUTHORITY, "缓落", Acore::StringFormat(" 未授权缓落 状态:{}", FormatMovementFlags(flags)), true, &data);
    }
    if ((flags & MOVEMENTFLAG_HOVER) && !(expected & MOVEMENTFLAG_HOVER) && !IsGraceActive(nowMs, data.flagGraceUntil[3]))
    {
        if (player->HasAuraType(SPELL_AURA_HOVER))
            data.expectedMoveFlags |= MOVEMENTFLAG_HOVER;
        else
            BuildReport(player, REPORT_AUTHORITY, "漂浮", Acore::StringFormat(" 未授权漂浮 状态:{}", FormatMovementFlags(flags)), true, &data);
    }

    // 3. Water-walk flag consistency (spoofed flag OR flat walking on water surface without flag)
    if ((flags & MOVEMENTFLAG_WATERWALKING) && !(expected & MOVEMENTFLAG_WATERWALKING) && !IsGraceActive(nowMs, data.flagGraceUntil[4]))
    {
        if (!player->IsAlive() || player->HasAuraType(SPELL_AURA_WATER_WALK) || player->HasAuraType(SPELL_AURA_GHOST))
            data.expectedMoveFlags |= MOVEMENTFLAG_WATERWALKING;
        else
            BuildReport(player, REPORT_AUTHORITY, "水面行走", Acore::StringFormat(" 未授权水行标志 状态:{}", FormatMovementFlags(flags)), false, &data);
    }
    else if (liquidStatus == LIQUID_MAP_WATER_WALK && !(flags & (MOVEMENTFLAG_WATERWALKING | MOVEMENTFLAG_FLYING | MOVEMENTFLAG_CAN_FLY | MOVEMENTFLAG_FALLING | MOVEMENTFLAG_SWIMMING)))
    {
        Position const& lastPos = data.GetLastMovementInfo().pos;
        bool const moved2d = (movementInfo.pos.GetPositionX() != lastPos.GetPositionX() || movementInfo.pos.GetPositionY() != lastPos.GetPositionY());
        if (moved2d && movementInfo.pos.GetPositionZ() == lastPos.GetPositionZ()
            && !(expected & MOVEMENTFLAG_WATERWALKING) && !IsGraceActive(nowMs, data.flagGraceUntil[4])
            && player->IsAlive() && !player->HasAuraType(SPELL_AURA_WATER_WALK) && !player->HasAuraType(SPELL_AURA_GHOST))
        {
            BuildReport(player, REPORT_AUTHORITY, "水面行走", Acore::StringFormat(" 水面平走无标志 状态:{}", FormatMovementFlags(flags)), false, &data);
        }
    }

    // 4. 定身强控（无视控制）：先复核服务端仍持有 UNIT_STATE_ROOT（防解控漏事件残留），
    //    再用锚点累计位移（>0.5码）抓出每帧只挪 0.4 码的“小碎步”绕过。
    if ((expected & MOVEMENTFLAG_ROOT) && !IsGraceActive(nowMs, data.flagGraceUntil[5])
        && !canTeleport && !player->IsBeingTeleported() && !data.impulseActive
        && !(flags & (MOVEMENTFLAG_FALLING | MOVEMENTFLAG_SWIMMING))
        && opcode != MSG_MOVE_FALL_LAND && data.GetLastOpcode() != MSG_MOVE_JUMP)
    {
        if (!player->HasUnitState(UNIT_STATE_ROOT))
        {
            data.expectedMoveFlags &= ~MOVEMENTFLAG_ROOT;
            data.hasRootAnchor = false;
        }
        else if (!data.hasRootAnchor)
        {
            data.rootAnchorPos = movementInfo.pos;
            data.hasRootAnchor = true;
        }
        else
        {
            float const dx = movementInfo.pos.GetPositionX() - data.rootAnchorPos.GetPositionX();
            float const dy = movementInfo.pos.GetPositionY() - data.rootAnchorPos.GetPositionY();
            if (dx * dx + dy * dy > 0.25f)
            {
                BuildReport(player, REPORT_AUTHORITY, "无视控制", Acore::StringFormat(" 定身移动 偏离:{:.2f} 状态:{}", std::sqrt(dx * dx + dy * dy), FormatMovementFlags(flags)), false, &data);
                data.rootAnchorPos = movementInfo.pos;
            }
        }
    }
    else
    {
        data.hasRootAnchor = false;
    }

    // 5. Anti-swim check (underwater without swimming flag)
    if (liquidStatus == LIQUID_MAP_UNDER_WATER && opcode != MSG_MOVE_JUMP
        && !(flags & (MOVEMENTFLAG_FALLING | MOVEMENTFLAG_SWIMMING))
        && player->GetAreaId() != 2100) // Maraudon
    {
        BuildReport(player, REPORT_AUTHORITY, "水下无游泳", Acore::StringFormat(" 水下无游泳标志 状态:{} 指令:{}", FormatMovementFlags(flags), FormatMoveOpcode(opcode)), false, &data);
    }
}

void AnticheatMgr::CheckKnockback(Player* player, MovementInfo const& movementInfo, uint32 opcode, AnticheatData& data, uint32 nowMs)
{
    if (!player->CanKnockback() || player->HasUnitState(UNIT_STATE_ROOT))
        return;

    // Only enforce reaction on real KnockbackFrom (not JumpTo / Disengage).
    if (!data.impulseIsKnockback)
    {
        player->SetCanKnockback(false);
        return;
    }

    auto clearKnockback = [&]()
    {
        player->SetCanKnockback(false);
        data.impulseIsKnockback = false;
    };

    float const distSq = movementInfo.pos.GetExactDistSq(data.impulseStartPos);
    bool const enteredFall = data.impulseSpeedZ > 0.01f && !data.impulseStartedFalling
        && (movementInfo.HasMovementFlag(MOVEMENTFLAG_FALLING) || opcode == MSG_MOVE_FALL_LAND);
    if (distSq > KNOCKBACK_MIN_DIST_SQ || enteredFall)
    {
        clearKnockback();
        return;
    }

    if (IsGraceActive(nowMs, data.impulseUntil))
        return;

    // Cold path: single directional VMap/GObject raycast along exact knockback vector.
    if (data.impulseSpeedXY <= 0.01f && data.impulseSpeedZ <= 0.01f)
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
        if (data.impulseSpeedXY > 0.01f)
        {
            constexpr float probeDist = 1.5f;
            blocked = !map->isInLineOfSight(sx, sy, sz + halfH,
                sx + data.impulseCos * probeDist, sy + data.impulseSin * probeDist, sz + halfH,
                player->GetPhaseMask(), LINEOFSIGHT_ALL_CHECKS, VMAP::ModelIgnoreFlags::Nothing);
        }
        else if (data.impulseSpeedZ > 0.01f)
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

    BuildReport(player, REPORT_KNOCKBACK, "防击退",
        Acore::StringFormat(" 击退未位移 xyz:{:.2f},{:.2f},{:.2f} 位移:{:.3f} 方向:{:.2f},{:.2f}",
            movementInfo.pos.GetPositionX(), movementInfo.pos.GetPositionY(), movementInfo.pos.GetPositionZ(),
            std::sqrt(distSq), data.impulseCos, data.impulseSin),
        true, &data);
    clearKnockback();
}

void AnticheatMgr::CheckTerrain(Player* player, MovementInfo const& movementInfo, uint32 opcode, AnticheatData& data, bool canTeleport, LiquidStatus liquidStatus)
{
    Position const& lastPos = data.GetLastMovementInfo().pos;
    float const posZ = movementInfo.pos.GetPositionZ();
    bool const moved2d = (movementInfo.pos.GetPositionX() != lastPos.GetPositionX() || movementInfo.pos.GetPositionY() != lastPos.GetPositionY());
    uint32 const flags = movementInfo.flags;
    uint32 const expected = data.expectedMoveFlags;

    // 忽略Z轴（统一覆盖：空中踏空平走 + 地下穿地挂；无掉落伤害已在服务端 HandleFall 结算，伪造缓落/漂浮/无重力由 CheckAuthority 拦截）
    if (!moved2d || canTeleport || player->IsBeingTeleported() || data.impulseActive || !player->IsAlive()
        || liquidStatus == LIQUID_MAP_ABOVE_WATER
        || data.GetLastOpcode() == MSG_MOVE_JUMP || opcode == MSG_MOVE_FALL_LAND
        || (flags & (MOVEMENTFLAG_CAN_FLY | MOVEMENTFLAG_FLYING | MOVEMENTFLAG_WATERWALKING | MOVEMENTFLAG_FALLING | MOVEMENTFLAG_SWIMMING))
        || (expected & (MOVEMENTFLAG_CAN_FLY | MOVEMENTFLAG_DISABLE_GRAVITY | MOVEMENTFLAG_FALLING_SLOW | MOVEMENTFLAG_HOVER | MOVEMENTFLAG_WATERWALKING)))
    {
        return;
    }

    float const pZ = player->GetPositionZ();
    float floorZ = 0.0f;
    if (!TryGetValidGroundZ(player->GetFloorZ(), floorZ))
        return;

    bool const flatMove = (lastPos.GetPositionZ() == posZ);
    bool const maybeHover = flatMove && (pZ >= floorZ + 2.5f);
    bool const maybeUnderground = (pZ < floorZ - 2.5f);
    if (!maybeHover && !maybeUnderground)
        return;

    if (player->IsInWater() || HasAnyExemptAura(player) || HasAnyFlightAura(player))
        return;

    switch (player->GetAreaId())
    {
        case 10: case 40: case 321: case 495: case 721:
        case 796: case 3789: case 3847: case 4161: case 4273:
            return;
        default:
            break;
    }

    float mapHeight = 0.0f;
    if (!TryGetValidGroundZ(player->GetMapHeight(player->GetPositionX(), player->GetPositionY(), pZ), mapHeight))
        return;

    // 空中踏空平走：高于 GetFloorZ 与 GetMapHeight 均 >= 2.5 码（排除 M2 桥面）
    if (maybeHover && pZ >= mapHeight + 2.5f)
    {
        if (!player->HasAuraType(SPELL_AURA_SAFE_FALL))
            BuildReport(player, REPORT_TERRAIN, "忽略Z轴",
                Acore::StringFormat(" 悬空 玩家Z:{:.2f} 地面Z:{:.2f} 离地:{:.2f} 状态:{} 指令:{} 地图:{}",
                    pZ, mapHeight, pZ - mapHeight, FormatMovementFlags(flags), FormatMoveOpcode(opcode), player->GetMapId()),
                false, &data);
        return;
    }

    // 地下穿地：低于有效地面 > 2.5 码（且 topZ == mapHeight 排除洞穴/多层建筑下层）
    if (maybeUnderground && pZ < mapHeight - 2.5f)
    {
        float topZ = 0.0f;
        if (TryGetValidGroundZ(player->GetMapHeight(player->GetPositionX(), player->GetPositionY(), MAX_HEIGHT), topZ)
            && topZ == mapHeight
            && !player->HasAuraType(SPELL_AURA_WATER_BREATHING))
        {
            BuildReport(player, REPORT_TERRAIN, "忽略Z轴",
                Acore::StringFormat(" 穿地 地面Z:{:.2f} 玩家Z:{:.2f} 深度:{:+.2f} 状态:{} 指令:{} 地图:{}",
                    floorZ, pZ, pZ - floorZ, FormatMovementFlags(flags), FormatMoveOpcode(opcode), player->GetMapId()),
                false, &data);
        }
    }
}

void AnticheatMgr::CheckBGStart(Player* player, MovementInfo const& movementInfo, AnticheatData& data)
{
    TeamId const teamId = player->GetTeamId();
    float const x = movementInfo.pos.GetPositionX();
    float const y = movementInfo.pos.GetPositionY();
    bool violated = false;

    switch (player->GetMapId())
    {
        case 30:  violated = (teamId == TEAM_ALLIANCE && (x < 770.0f || x > 940.31f || y < -525.0f)) || (teamId == TEAM_HORDE && (y > -535.0f || x > -1283.33f || y < -716.0f)); break;
        case 489:
            if (!(movementInfo.HasMovementFlag(MOVEMENTFLAG_FALLING_FAR) || data.GetLastOpcode() == MSG_MOVE_JUMP) && movementInfo.pos.GetPositionZ() > 380.0f)
                violated = true;
            violated = violated || (teamId == TEAM_ALLIANCE && (x < 1490.0f || y > 1500.0f || y < 1450.0f)) || (teamId == TEAM_HORDE && (x > 957.0f || y < 1416.0f || y > 1466.0f));
            break;
        case 529: violated = (teamId == TEAM_ALLIANCE && (x < 1270.0f || y < 1258.0f || y > 1361.0f)) || (teamId == TEAM_HORDE && (x > 730.0f || y > 724.8f)); break;
        case 566: violated = (teamId == TEAM_ALLIANCE && (x < 2512.0f || y > 1610.0f || y < 1584.0f)) || (teamId == TEAM_HORDE && (x > 1816.0f || y > 1554.0f || y < 1526.0f)); break;
        case 628: violated = (teamId == TEAM_ALLIANCE && (x > 412.0f || y < -911.0f || y > -760.0f)) || (teamId == TEAM_HORDE && (x < 1147.8f || y < -855.0f || y > -676.0f)); break;
        default:  return;
    }

    if (violated)
        BuildReport(player, REPORT_MOVEMENT, "战场抢跑", Acore::StringFormat(" xyz:{:.1f},{:.1f},{:.1f}", x, y, movementInfo.pos.GetPositionZ()), true, &data);
}

void AnticheatMgr::PatchJailAuras()
{
    // 启动时兜底补齐反外挂监禁标记属性（主定义在 world.spell_dbc，此处额外补上 AttributesCu 强制存档）
    if (SpellInfo* spell = const_cast<SpellInfo*>(sSpellMgr->GetSpellInfo(JAIL_AURA)))
    {
        spell->Attributes |= SPELL_ATTR0_DO_NOT_DISPLAY | SPELL_ATTR0_AURA_IS_DEBUFF | SPELL_ATTR0_NO_IMMUNITIES | SPELL_ATTR0_NO_AURA_CANCEL;
        spell->AttributesEx |= SPELL_ATTR1_NO_AURA_ICON;
        spell->AttributesEx3 |= SPELL_ATTR3_ALLOW_AURA_WHILE_DEAD;
        spell->AttributesEx4 |= SPELL_ATTR4_ALLOW_ENETRING_ARENA;
        spell->AttributesEx5 &= ~SPELL_ATTR5_REMOVE_ENTERING_ARENA;
        spell->AttributesEx7 &= ~SPELL_ATTR7_DISABLE_AURA_WHILE_DEAD;
        spell->AttributesCu |= SPELL_ATTR0_CU_FORCE_AURA_SAVING;
        spell->AttributesCu &= ~SPELL_ATTR0_CU_AURA_CANNOT_BE_SAVED;
        spell->Dispel = 0;
        spell->AuraInterruptFlags = 0;
        spell->Mechanic = 0;
        for (uint8 i = 0; i < MAX_SPELL_EFFECTS; ++i)
            spell->Effects[i].Mechanic = MECHANIC_NONE;
    }
}

void AnticheatMgr::JailPlayer(Player* player)
{
    if (!player)
        return;

    WorldLocation loc(JAIL_MAP_ID, JAIL_X, JAIL_Y, JAIL_Z, JAIL_O);
    player->SetHomebind(loc, JAIL_AREA_ID);
    player->TeleportTo(loc);
    if (Aura* a = player->AddAura(JAIL_AURA, player))
        a->SetDuration(-1);
}

void AnticheatMgr::ParolePlayer(Player* player)
{
    if (!player)
        return;

    player->RemoveAura(JAIL_AURA);
    if (player->GetTeamId() == TEAM_ALLIANCE)
    {
        WorldLocation loc(0, -8833.37f, 628.62f, 94.00f, 1.06f);
        player->SetHomebind(loc, 1519);
        player->TeleportTo(loc);
    }
    else
    {
        WorldLocation loc(1, 1569.59f, -4397.63f, 7.7f, 0.54f);
        player->SetHomebind(loc, 1653);
        player->TeleportTo(loc);
    }

    AnticheatDeleteCommand(player->GetGUID());
}

void AnticheatMgr::HandlePlayerLogin(Player* player)
{
    // 仅使用当前周期的内存违规计数，不回读历史统计
    AnticheatData& data = m_Players[player->GetGUID()];
    data.SetPosition(player->GetPositionX(), player->GetPositionY(), player->GetPositionZ(), player->GetOrientation(), player->GetMapId());
    data.ResetSpeedBase();
    data.ClearImpulse();
    data.lastSpeedMoveType = static_cast<uint8>(ResolveMoveTypeFromFlags(player->GetUnitMovementFlags()));
    data.lastSpeedModeRate = player->GetSpeed(static_cast<UnitMoveType>(data.lastSpeedMoveType));
    SyncExpectedMoveFlags(player, data);
}

void AnticheatMgr::HandlePlayerLogout(Player* player)
{
    auto it = m_Players.find(player->GetGUID());
    if (it == m_Players.end())
        return;

    FlushReportDelta(player->GetGUID().GetCounter(), it->second);
    // 同周期内保留有违规记录者的内存状态（防止被踢重登清零）；零记录者立即释放
    if (!HasAnyReports(it->second))
        m_Players.erase(it);
}

void AnticheatMgr::HandlePlayerSpellCast(Player* player, uint32 spellId)
{
    if (std::find(m_exemptCastSpellIds.begin(), m_exemptCastSpellIds.end(), spellId) == m_exemptCastSpellIds.end())
        return;

    auto it = m_Players.find(player->GetGUID());
    if (it == m_Players.end())
        return;

    uint32 const latency = player->GetSession() ? player->GetSession()->GetLatency() : 0;
    it->second.skipNextCheck = true;
    it->second.ResetSpeedBase();
    ExtendGrace(it->second.externalSpeedGraceUntil, getMSTime(), ComputeSpeedGraceMs(latency));
}

void AnticheatMgr::HandlePlayerBeforeTeleport(Player* player)
{
    auto it = m_Players.find(player->GetGUID());
    if (it == m_Players.end())
        return;

    uint32 const latency = player->GetSession() ? player->GetSession()->GetLatency() : 0;
    it->second.ResetSpeedBase();
    it->second.lastMoveServerTimeMs = 0;
    ExtendGrace(it->second.externalSpeedGraceUntil, getMSTime(), ComputeSpeedGraceMs(latency));
}

void AnticheatMgr::HandlePlayerMapChanged(Player* player)
{
    auto it = m_Players.find(player->GetGUID());
    if (it == m_Players.end())
        return;

    it->second.ResetSpeedBase();
    it->second.ClearImpulse();
    it->second.lastMoveServerTimeMs = 0;
    it->second.lastSpeedMoveType = static_cast<uint8>(ResolveMoveTypeFromFlags(player->GetUnitMovementFlags()));
    it->second.lastSpeedModeRate = player->GetSpeed(static_cast<UnitMoveType>(it->second.lastSpeedMoveType));
    SyncExpectedMoveFlags(player, it->second);
}

void AnticheatMgr::HandlePlayerUpdateZone(Player* player, uint32 newArea)
{
    // 统一在 UpdateZone（覆盖上线/跨图/同图传送/复活）检查反外挂监禁标记，离开 GM 岛必定抓回；仅对全服通告做全局 1 秒节流
    if (player->HasAura(JAIL_AURA) && newArea != JAIL_AREA_ID)
    {
        WorldLocation loc(JAIL_MAP_ID, JAIL_X, JAIL_Y, JAIL_Z, JAIL_O);
        player->SetHomebind(loc, JAIL_AREA_ID);
        if (player->TeleportTo(loc))
        {
            static uint32 lastJailMsgMs = 0;
            uint32 const nowMs = getMSTime();
            if (lastJailMsgMs == 0 || getMSTimeDiff(lastJailMsgMs, nowMs) >= 1000u)
            {
                lastJailMsgMs = nowMs ? nowMs : 1u;
                std::string msg = Acore::StringFormat("|cffff0000[反外挂] 玩家 |Hplayer:{}|h[{}]|h 尝试越狱失败，已重新监禁。|r", player->GetName(), player->GetName());
                sWorldSessionMgr->SendServerMessage(SERVER_MSG_STRING, msg.c_str());
            }
        }
    }
}

void AnticheatMgr::HandlePlayerUnderAckMount(Player* player)
{
    auto it = m_Players.find(player->GetGUID());
    if (it == m_Players.end())
        return;

    AnticheatData& data = it->second;
    float const currentSpeed = player->GetSpeed(static_cast<UnitMoveType>(data.lastSpeedMoveType));
    if (data.lastSpeedModeRate > currentSpeed + 0.05f)
    {
        uint32 const latency = player->GetSession() ? player->GetSession()->GetLatency() : 0;
        ExtendSpeedGrace(data, data.lastSpeedModeRate, getMSTime(), ComputeSpeedGraceMs(latency));
    }
}

void AnticheatMgr::HandlePlayerKnockback(Player* player, float vcos, float vsin, float speedXY, float speedZ)
{
    auto it = m_Players.find(player->GetGUID());
    if (it == m_Players.end())
        return;

    uint32 const nowMs = getMSTime();
    uint32 const latency = player->GetSession() ? player->GetSession()->GetLatency() : 0;
    // 按 3.3.5 重力加速度估算抛物线滞空时长（t = 2 * Vz / g），叠加双倍延迟与余量并钳制在 1.8s~6.0s
    float const airtimeSec = speedZ > 0.0f ? (2.0f * speedZ / WOW_GRAVITY) : 0.0f;
    uint32 const maxMs = std::clamp(static_cast<uint32>(airtimeSec * 1000.0f) + latency * 2u + 1200u, IMPULSE_MIN_MS, IMPULSE_MAX_MS);

    AnticheatData& d = it->second;
    d.impulseStartPos = player->GetPosition();
    d.impulseCos = vcos;
    d.impulseSin = vsin;
    d.impulseSpeedXY = std::max(0.0f, speedXY);
    d.impulseSpeedZ = std::max(0.0f, speedZ);
    d.impulseStartMs = nowMs;
    d.impulseUntil = (nowMs + maxMs == 0) ? 1u : (nowMs + maxMs);
    d.impulseActive = true;
    d.impulseStartedFalling = player->HasUnitMovementFlag(MOVEMENTFLAG_FALLING);
    d.impulseIsKnockback = player->CanKnockback();
}

void AnticheatMgr::HandleServerMoveState(Player* player, uint32 moveFlag, bool enable)
{
    if ((moveFlag & AUTH_FLAG_MASK) == 0 || player->m_mover != player)
        return;

    auto it = m_Players.find(player->GetGUID());
    if (it == m_Players.end())
        return;

    AnticheatData& d = it->second;
    uint32 const nowMs = getMSTime();
    uint32 const latency = player->GetSession() ? player->GetSession()->GetLatency() : 0;

    if (enable)
        d.expectedMoveFlags |= moveFlag;
    else
        d.expectedMoveFlags &= ~moveFlag;

    if (moveFlag == MOVEMENTFLAG_ROOT)
        d.hasRootAnchor = false;

    if (int idx = FlagToIndex(moveFlag); idx >= 0)
        ExtendGrace(d.flagGraceUntil[idx], nowMs, ComputeControlGraceMs(latency));
}

uint32 AnticheatMgr::SaveDirtyReports()
{
    uint32 savedCount = 0;
    for (auto& [guid, d] : m_Players)
        if (FlushReportDelta(guid.GetCounter(), d))
            ++savedCount;
    return savedCount;
}

void AnticheatMgr::ResetDailyCounters()
{
    // 先把未落库增量全部累加进数据库（永不清库），再重置内存计数并回收离线条目
    SaveDirtyReports();
    for (auto it = m_Players.begin(); it != m_Players.end(); )
    {
        if (!ObjectAccessor::FindConnectedPlayer(it->first))
        {
            it = m_Players.erase(it);
        }
        else
        {
            ResetReportData(it->second);
            ++it;
        }
    }
}

uint32 AnticheatMgr::GetTotalReports(ObjectGuid guid)
{
    auto it = m_Players.find(guid);
    return it != m_Players.end() ? it->second.GetTotalReports() : 0;
}

float AnticheatMgr::GetAverage(ObjectGuid guid)
{
    auto it = m_Players.find(guid);
    if (it == m_Players.end())
        return 0.0f;
    return ComputeAverage(it->second, static_cast<uint32>(GameTime::GetGameTime().count()));
}

uint32 AnticheatMgr::GetTypeReports(ObjectGuid guid, ReportTypes type)
{
    auto it = m_Players.find(guid);
    return it != m_Players.end() ? it->second.GetTypeReports(type) : 0;
}

char const* AnticheatMgr::GetReportNameFromReportType(ReportTypes reportType) const
{
    switch (reportType)
    {
        case REPORT_MOVEMENT:  return "运动异常";
        case REPORT_AUTHORITY: return "状态异常";
        case REPORT_KNOCKBACK: return "防击退";
        case REPORT_TERRAIN:   return "地形异常";
        default:               return "未知";
    }
}

void AnticheatMgr::SendGMReport(Player* player, AnticheatData const& data, ReportTypes category, char const* reason, std::string const& detail, bool critical)
{
    uint32 const counter = data.GetTypeReports(category);
    uint32 const total = data.GetTotalReports();
    uint32 const freq = critical ? m_alertFreqCritical : m_alertFreqNormal;
    if ((counter - 1) % freq != 0)
        return;

    uint32 const latency = player->GetSession() ? player->GetSession()->GetLatency() : 0;
    std::string goXYZ = Acore::StringFormat(".go xyz {:.2f} {:.2f} {:.2f} {} {:.2f}",
        player->GetPositionX(), player->GetPositionY(), player->GetPositionZ() + 1.0f,
        player->GetMapId(), player->GetOrientation());

    LOG_INFO("anticheat.module", "AnticheatMgr:: {}({}) detected player {} ({}) #{} (total: {}) - Latency: {} ms - IP: {}{} - At: {}",
        GetReportNameFromReportType(category), reason, player->GetName(), player->GetGUID().ToString(), counter, total, latency,
        player->GetSession()->GetRemoteAddress(), detail, goXYZ);

    DoToAllGMs(m_alertBroadcastAll, [&](Player* gm)
        {
            ChatHandler chat(gm->GetSession());
            chat.PSendSysMessage("{} 命中反外挂类型 {} 第{}次(累计{}) 延迟: {}ms{}",
                chat.playerLink(player->GetName()), reason, counter, total, latency, detail);
        });
}

void AnticheatMgr::BuildReport(Player* player, ReportTypes category, char const* reason, std::string const& detail, bool critical, AnticheatData* dataPtr)
{
    AnticheatData& data = dataPtr ? *dataPtr : m_Players[player->GetGUID()];

    if (!critical)
    {
        uint32 const actualTime = getMSTime();
        if (!data.GetTempReportsTimer(category))
            data.SetTempReportsTimer(actualTime, category);

        if (getMSTimeDiff(data.GetTempReportsTimer(category), actualTime) < 3000)
        {
            data.SetTempReports(data.GetTempReports(category) + 1, category);
            if (data.GetTempReports(category) < 3)
                return;
        }
        else
        {
            data.SetTempReportsTimer(actualTime, category);
            data.SetTempReports(1, category);
            return;
        }
    }

    uint32 const nowSec = static_cast<uint32>(GameTime::GetGameTime().count());
    if (!data.GetCreationTime() || data.GetCreationTime() > nowSec)
        data.SetCreationTime(nowSec);

    data.SetTotalReports(data.GetTotalReports() + 1);
    data.SetTypeReports(category, data.GetTypeReports(category) + 1);
    ++data.pendingTotal;
    ++data.pendingType[category];

    uint32 const totalReports = data.GetTotalReports();
    SendGMReport(player, data, category, reason, detail, critical);

    // Independent repeating punishment milestones (0 = disabled). Priority: Ban > Jail > Kick.
    uint32 kickCount = data.GetKickCount();
    uint32 jailCount = data.GetJailCount();
    uint32 banCount = data.GetBanCount();
    bool const kickEnabled = m_reportsForKick > 0;
    bool const jailEnabled = m_reportsForJail > 0;
    bool const banEnabled = m_reportsForBan > 0;
    bool const reachedKick = kickEnabled && totalReports >= (kickCount + 1) * m_reportsForKick;
    bool const reachedJail = jailEnabled && totalReports >= (jailCount + 1) * m_reportsForJail;
    bool const reachedBan = banEnabled && totalReports >= (banCount + 1) * m_reportsForBan;

    auto announce = [&](bool broadcast, char const* serverText, char const* gmSuffix)
    {
        if (broadcast)
        {
            std::string msg = Acore::StringFormat("[反外挂] 玩家 |Hplayer:{}|h[{}]|h {}", player->GetName(), player->GetName(), serverText);
            sWorldSessionMgr->SendServerMessage(SERVER_MSG_STRING, msg.c_str());
        }
        else
        {
            DoToAllGMs(m_alertBroadcastAll, [&](Player* gm)
                {
                    ChatHandler chat(gm->GetSession());
                    chat.PSendSysMessage("{} {}", chat.playerLink(player->GetName()), gmSuffix);
                });
        }
    };

    auto applyJail = [&]()
    {
        LOG_INFO("anticheat.module", "AnticheatMgr:: Auto-jail player {} ({}) (total: {}, jail #{})", player->GetName(), player->GetGUID().ToString(), totalReports, jailCount);
        JailPlayer(player);
        announce(m_announceJail, "多次触发反外挂检测，已被监禁。", "触发反外挂阈值，已自动监禁！");
    };

    auto commitPunishment = [&](uint32 newKick, uint32 newJail, uint32 newBan)
    {
        data.pendingKick += (newKick - kickCount);
        data.pendingJail += (newJail - jailCount);
        data.pendingBan  += (newBan - banCount);
        kickCount = newKick;
        jailCount = newJail;
        banCount  = newBan;
        data.SetKickCount(kickCount);
        data.SetJailCount(jailCount);
        data.SetBanCount(banCount);
        FlushReportDelta(player->GetGUID().GetCounter(), data);
    };

    if (reachedBan)
    {
        bool const needJailFirst = jailEnabled && (jailCount == 0 || reachedJail);
        commitPunishment(
            kickEnabled ? std::max(kickCount, totalReports / m_reportsForKick) : kickCount,
            jailEnabled ? std::max(needJailFirst ? jailCount + 1 : jailCount, totalReports / m_reportsForJail) : jailCount,
            std::max(banCount + 1, totalReports / m_reportsForBan));

        if (needJailFirst)
            applyJail();

        LOG_INFO("anticheat.module", "AnticheatMgr:: Auto-ban player {} ({}) (total: {}, ban #{}, jails: {}, kicks: {})", player->GetName(), player->GetGUID().ToString(), totalReports, banCount, jailCount, kickCount);
        std::string accountName;
        AccountMgr::GetName(player->GetSession()->GetAccountId(), accountName);
        sBan->BanAccount(accountName, "0s", "Anticheat module Auto Banned Account for Reach Cheat Threshhold", "Server");
        announce(m_announceBan, "多次触发反外挂检测，已被封禁。", "触发反外挂阈值，已自动封禁账号！");
    }
    else if (reachedJail)
    {
        commitPunishment(
            kickEnabled ? std::max(kickCount, totalReports / m_reportsForKick) : kickCount,
            std::max(jailCount + 1, totalReports / m_reportsForJail),
            banCount);
        applyJail();
    }
    else if (reachedKick)
    {
        commitPunishment(std::max(kickCount + 1, totalReports / m_reportsForKick), jailCount, banCount);
        LOG_INFO("anticheat.module", "AnticheatMgr:: Auto-kick player {} ({}) (total: {}, kick #{})", player->GetName(), player->GetGUID().ToString(), totalReports, kickCount);
        player->GetSession()->KickPlayer(true);
        announce(m_announceKick, "多次触发反外挂检测，已被踢出游戏。", "触发反外挂阈值，已自动踢出！");
    }
}

void AnticheatMgr::AnticheatGlobalCommand(ChatHandler* handler)
{
    uint32 const nowSec = static_cast<uint32>(GameTime::GetGameTime().count());
    struct OnlineStat { Player* player; uint32 total; float avg; };
    std::vector<OnlineStat> top;
    top.reserve(m_Players.size());
    for (auto const& [guid, data] : m_Players)
    {
        if (data.GetTotalReports() == 0)
            continue;
        if (Player* p = ObjectAccessor::FindConnectedPlayer(guid))
            top.push_back({ p, data.GetTotalReports(), ComputeAverage(data, nowSec) });
    }

    if (top.empty())
    {
        handler->PSendSysMessage("未找到违规记录。");
        return;
    }

    std::sort(top.begin(), top.end(), [](OnlineStat const& a, OnlineStat const& b) { return a.total > b.total; });
    if (top.size() > 3)
        top.resize(3);

    handler->PSendSysMessage("=============================");
    handler->PSendSysMessage("违规次数最多的在线玩家:");
    for (auto const& s : top)
        handler->PSendSysMessage("玩家: {} 累计次数: {} 平均频率: {}", handler->playerLink(s.player->GetName()), s.total, s.avg);
}

void AnticheatMgr::AnticheatDeleteCommand(ObjectGuid guid)
{
    if (!guid)
    {
        for (auto& [k, data] : m_Players)
            ResetReportData(data);
        CharacterDatabase.Execute("DELETE FROM `模块_反外挂`;");
    }
    else
    {
        auto it = m_Players.find(guid);
        if (it != m_Players.end())
            ResetReportData(it->second);
        CharacterDatabase.Execute("DELETE FROM `模块_反外挂` WHERE `guid` = {};", guid.GetCounter());
    }
}

void AnticheatMgr::AnticheatPurgeCommand(ChatHandler* /*handler*/)
{
    CharacterDatabase.Execute("TRUNCATE TABLE `模块_反外挂`;");
    for (auto& [k, data] : m_Players)
        ResetReportData(data);
}

void AnticheatMgr::LoadConfig()
{
    m_enabled = sConfigMgr->GetOption<bool>("Anticheat.Enabled", false);
    m_enabledOnGmAccounts = sConfigMgr->GetOption<bool>("Anticheat.EnabledOnGmAccounts", false);
    m_loginMessage = sConfigMgr->GetOption<bool>("Anticheat.LoginMessage", true);
    m_saveReportsTime = sConfigMgr->GetOption<uint32>("Anticheat.SaveReportsTime", 601);
    m_resetDays = sConfigMgr->GetOption<uint32>("Anticheat.ResetDays", 1);

    m_detectMovement = sConfigMgr->GetOption<bool>("Anticheat.Detect.Movement", true);
    m_detectAuthority = sConfigMgr->GetOption<bool>("Anticheat.Detect.Authority", true);
    m_detectKnockback = sConfigMgr->GetOption<bool>("Anticheat.Detect.Knockback", true);
    m_detectTerrain = sConfigMgr->GetOption<bool>("Anticheat.Detect.Terrain", true);

    float const tolerancePct = std::max(0.0f, sConfigMgr->GetOption<float>("Anticheat.SpeedLimitTolerance", 4.0f));
    m_speedAllowedMultiplier = 1.0f + tolerancePct * 0.01f;

    m_alertFreqNormal = std::max(1u, sConfigMgr->GetOption<uint32>("Anticheat.AlertFrequency.Normal", 5));
    m_alertFreqCritical = std::max(1u, sConfigMgr->GetOption<uint32>("Anticheat.AlertFrequency.Critical", 1));
    m_alertBroadcastAll = sConfigMgr->GetOption<bool>("Anticheat.AlertBroadcastAll", false);

    m_reportsForKick = sConfigMgr->GetOption<uint32>("Anticheat.ReportsForKick", 10);
    m_reportsForJail = sConfigMgr->GetOption<uint32>("Anticheat.ReportsForJail", 50);
    m_reportsForBan = sConfigMgr->GetOption<uint32>("Anticheat.ReportsForBan", 70);
    m_announceKick = sConfigMgr->GetOption<bool>("Anticheat.AnnounceKick", true);
    m_announceJail = sConfigMgr->GetOption<bool>("Anticheat.AnnounceJail", true);
    m_announceBan = sConfigMgr->GetOption<bool>("Anticheat.AnnounceBan", true);

    ParseSpellIds(sConfigMgr->GetOption<std::string>("Anticheat.ExemptAuraIDs", ""), m_exemptAuraIds);
    ParseSpellIds(sConfigMgr->GetOption<std::string>("Anticheat.ExemptCastSpellIDs", ""), m_exemptCastSpellIds);

    LOG_INFO("module", "Anticheat (server-auth): loaded - Move:{} Auth:{} KB:{} Terrain:{} Tol:{}% ResetDays:{} ExemptAuras:{} ExemptCasts:{}",
        m_detectMovement, m_detectAuthority, m_detectKnockback, m_detectTerrain,
        tolerancePct, m_resetDays, m_exemptAuraIds.size(), m_exemptCastSpellIds.size());
}
