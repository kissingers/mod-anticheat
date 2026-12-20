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

#ifndef SC_ACDATA_H
#define SC_ACDATA_H

#include "Common.h"
#include "Object.h"

constexpr uint8 MAX_REPORT_TYPES = 4;
constexpr uint8 AUTH_FLAG_COUNT = 6;

class AnticheatData
{
public:
    AnticheatData() = default;
    ~AnticheatData() = default;

    void SetLastInformations(MovementInfo const& movementInfo, uint32 opcode, uint32 mapId)
    {
        lastMovementInfo = movementInfo;
        lastOpcode = opcode;
        lastMapId = mapId;
    }
    uint32 GetLastOpcode() const { return lastOpcode; }

    void SetPosition(float x, float y, float z, float o, uint32 mapId)
    {
        lastMovementInfo.pos = { x, y, z, o };
        lastMapId = mapId;
    }

    MovementInfo const& GetLastMovementInfo() const { return lastMovementInfo; }
    void SetLastMovementInfo(MovementInfo const& moveInfo) { lastMovementInfo = moveInfo; }

    uint32 GetLastMapId() const { return lastMapId; }
    void SetLastMapId(uint32 mapId) { lastMapId = mapId; }

    uint32 GetTotalReports() const { return totalReports; }
    void SetTotalReports(uint32 val) { totalReports = val; }

    uint32 GetTypeReports(uint8 type) const { return typeReports[type]; }
    void SetTypeReports(uint8 type, uint32 amount) { typeReports[type] = amount; }

    uint32 GetCreationTime() const { return creationTime; }
    void SetCreationTime(uint32 val) { creationTime = val; }

    uint32 GetTempReports(uint8 type) const { return tempReports[type]; }
    void SetTempReports(uint32 amount, uint8 type) { tempReports[type] = amount; }

    uint32 GetTempReportsTimer(uint8 type) const { return tempReportsTimer[type]; }
    void SetTempReportsTimer(uint32 time, uint8 type) { tempReportsTimer[type] = time; }

    uint32 GetKickCount() const { return kickCount; }
    void SetKickCount(uint32 val) { kickCount = val; }
    uint32 GetJailCount() const { return jailCount; }
    void SetJailCount(uint32 val) { jailCount = val; }
    uint32 GetBanCount() const { return banCount; }
    void SetBanCount(uint32 val) { banCount = val; }

    void ResetSpeedBase()
    {
        hasSpeedBase = false;
        speedBaseTime = 0;
        speedBaseMapId = 0;
        overspeedDebt = 0.0f;
        climbDebt = 0.0f;
        isAirborne = false;
        airborneSpeedRate = 0.0f;
    }

    void SetSpeedBase(Position const& pos, uint32 time, uint32 mapId)
    {
        speedBasePos = pos;
        speedBaseTime = time;
        speedBaseMapId = mapId;
        hasSpeedBase = true;
    }

    void ClearImpulse()
    {
        impulseActive = false;
        impulseIsKnockback = false;
        impulseStartedFalling = false;
        impulseUntil = 0;
        impulseSpeedXY = 0.0f;
        impulseSpeedZ = 0.0f;
    }

    // Server-authority movement capability state (bitmask + per-flag ACK grace windows)
    uint32 expectedMoveFlags = 0;
    uint32 flagGraceUntil[AUTH_FLAG_COUNT] = {};
    bool moveFlagsSynced = false;

    // Server-issued physics impulse envelope (KnockbackFrom / JumpTo)
    Position impulseStartPos;
    float impulseCos = 0.0f;
    float impulseSin = 0.0f;
    float impulseSpeedXY = 0.0f;
    float impulseSpeedZ = 0.0f;
    uint32 impulseStartMs = 0;
    uint32 impulseUntil = 0;
    bool impulseActive = false;
    bool impulseStartedFalling = false;
    bool impulseIsKnockback = false;

    // Kinematics baseline & bounded grace state
    Position speedBasePos;
    uint32 speedBaseTime = 0;
    uint32 speedBaseMapId = 0;
    float speedGraceRate = 0.0f;
    uint32 speedGraceUntil = 0;
    float airborneSpeedRate = 0.0f;
    float lastSpeedModeRate = 0.0f;
    uint32 externalSpeedGraceUntil = 0;
    uint32 lastMoveServerTimeMs = 0;
    uint32 lastTeleportLagExemptMs = 0;
    uint32 timeRollbackWindowMs = 0;
    uint32 timeRollbackCount = 0;
    float overspeedDebt = 0.0f;
    float climbDebt = 0.0f;
    uint8 lastSpeedMoveType = 1; // MOVE_RUN
    bool hasSpeedBase = false;
    bool isAirborne = false;
    bool skipNextCheck = false;

    // Root anchor for IgnoreControl check
    Position rootAnchorPos;
    bool hasRootAnchor = false;

    bool HasPendingReports() const
    {
        return pendingTotal > 0 || pendingKick > 0 || pendingJail > 0 || pendingBan > 0;
    }

    void ClearPending()
    {
        pendingTotal = 0;
        for (uint8 i = 0; i < MAX_REPORT_TYPES; ++i)
            pendingType[i] = 0;
        pendingKick = 0;
        pendingJail = 0;
        pendingBan = 0;
    }

    // 尚未刷写到数据库的增量（用于重启/定时清零内存时仍保留 DB 历史累计）
    uint32 pendingTotal = 0;
    uint32 pendingType[MAX_REPORT_TYPES] = {};
    uint32 pendingKick = 0;
    uint32 pendingJail = 0;
    uint32 pendingBan = 0;

private:
    uint32 lastOpcode = 0;
    MovementInfo lastMovementInfo;
    uint32 lastMapId = 0;
    uint32 totalReports = 0;
    uint32 typeReports[MAX_REPORT_TYPES] = {};
    uint32 tempReports[MAX_REPORT_TYPES] = {};
    uint32 tempReportsTimer[MAX_REPORT_TYPES] = {};
    uint32 creationTime = 0;
    uint32 kickCount = 0;
    uint32 jailCount = 0;
    uint32 banCount = 0;
};

#endif
