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

#include "AnticheatMgr.h"

#define MAX_REPORT_TYPES 14

class AnticheatData
{
public:
    AnticheatData();
    ~AnticheatData();

    void SetLastInformations(MovementInfo const& movementInfo, uint32 opcode, uint32 mapId);

    void SetLastOpcode(uint32 opcode);
    uint32 GetLastOpcode() const;

    const MovementInfo& GetLastMovementInfo() const;
    void SetLastMovementInfo(MovementInfo const& moveInfo);

    [[nodiscard]] uint32 GetLastMapId() const { return lastMapId; }
    void SetLastMapId(uint32 mapId) { lastMapId = mapId; }

    void SetPosition(float x, float y, float z, float o, uint32 mapId);

    uint32 GetTotalReports() const;
    void SetTotalReports(uint32 _totalReports);

    uint32 GetTypeReports(uint8 type) const;
    void SetTypeReports(uint8 type, uint32 amount);

    float GetAverage() const;
    void SetAverage(float _average);

    uint32 GetCreationTime() const;
    void SetCreationTime(uint32 creationTime);

    void SetTempReports(uint32 amount, uint8 type);
    uint32 GetTempReports(uint8 type);

    void SetTempReportsTimer(uint32 time, uint8 type);
    uint32 GetTempReportsTimer(uint8 type);

    [[nodiscard]] bool GetJustUsedMovementSpell() const { return justUsedMovementSpell; }
    void SetJustUsedMovementSpell(bool value) { justUsedMovementSpell = value; }

    [[nodiscard]] uint32 GetKickCount() const { return kickCount; }
    void SetKickCount(uint32 count) { kickCount = count; }

    [[nodiscard]] uint32 GetJailCount() const { return jailCount; }
    void SetJailCount(uint32 count) { jailCount = count; }

    [[nodiscard]] uint32 GetBanCount() const { return banCount; }
    void SetBanCount(uint32 count) { banCount = count; }

    void ResetSpeedBase()
    {
        hasSpeedBase = false;
        isAirborne = false;
        airborneSpeedRate = 0.0f;
        overspeedDebt = 0.0f;
        climbDebt = 0.0f;
    }

    void SetSpeedBase(Position const& pos, uint32 timeMs, uint32 mapId)
    {
        speedBasePos = pos;
        speedBaseTime = timeMs;
        speedBaseMapId = mapId;
        hasSpeedBase = true;
    }

    // Lightweight inline speed state (zero heap allocation)
    Position speedBasePos;
    uint32 speedBaseTime = 0;
    uint32 speedBaseMapId = 0;
    float speedGraceRate = 0.0f;
    uint32 speedGraceUntil = 0;
    float airborneSpeedRate = 0.0f;
    float lastSpeedModeRate = 0.0f;
    uint32 externalSpeedGraceUntil = 0;
    uint32 rootGraceUntil = 0;
    Position rootAnchorPos;
    uint32 knockbackGraceUntil = 0;
    Position knockbackStartPos;
    float knockbackCos = 0.0f;
    float knockbackSin = 0.0f;
    float knockbackSpeedXY = 0.0f;
    float knockbackSpeedZ = 0.0f;
    bool hasKnockbackDir = false;
    bool knockbackStartedFalling = false;
    uint32 lastMoveServerTimeMs = 0;
    uint32 lastTeleportLagExemptMs = 0;
    uint32 timeRollbackWindowMs = 0;
    uint32 timeRollbackCount = 0;
    float overspeedDebt = 0.0f;
    float climbDebt = 0.0f;
    uint8 lastSpeedMoveType = 1; // MOVE_RUN
    bool hasSpeedBase = false;
    bool isAirborne = false;
    bool hasRootAnchor = false;
    bool isDirty = false;
private:
    uint32 lastOpcode;
    MovementInfo lastMovementInfo;
    uint32 lastMapId;
    uint32 totalReports;
    uint32 typeReports[MAX_REPORT_TYPES];
    float average;
    uint32 creationTime;
    uint32 tempReports[MAX_REPORT_TYPES];
    uint32 tempReportsTimer[MAX_REPORT_TYPES];
    bool justUsedMovementSpell;
    uint32 kickCount = 0;
    uint32 jailCount = 0;
    uint32 banCount = 0;
};

#endif
