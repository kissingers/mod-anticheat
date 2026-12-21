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

#ifndef SC_ACMGR_H
#define SC_ACMGR_H

#include "Common.h"
#include "SharedDefines.h"
#include "ScriptMgr.h"
#include "AnticheatData.h"
#include "Chat.h"
#include <unordered_map>
#include <vector>

class Player;

// Matches the 4 category columns in `模块_反外挂`
enum ReportTypes : uint8
{
    REPORT_MOVEMENT  = 0,
    REPORT_AUTHORITY = 1,
    REPORT_KNOCKBACK = 2,
    REPORT_TERRAIN   = 3
};

typedef std::unordered_map<ObjectGuid, AnticheatData> AnticheatPlayersDataMap;

class AnticheatMgr
{
    AnticheatMgr() = default;
    ~AnticheatMgr() = default;

public:
    static AnticheatMgr* instance()
    {
        static AnticheatMgr instance;
        return &instance;
    }

    void StartHackDetection(Player* player, MovementInfo const& movementInfo, uint32 opcode);
    uint32 SaveDirtyReports();
    void ResetDailyCounters();

    void HandlePlayerLogin(Player* player);
    void HandlePlayerLogout(Player* player);
    void HandlePlayerSpellCast(Player* player, uint32 spellId);
    void HandlePlayerBeforeTeleport(Player* player);
    void HandlePlayerMapChanged(Player* player);
    void HandlePlayerUpdateZone(Player* player, uint32 newArea);
    void HandlePlayerUnderAckMount(Player* player);
    void HandlePlayerKnockback(Player* player, float vcos, float vsin, float speedXY, float speedZ);
    void HandleServerMoveState(Player* player, uint32 moveFlag, bool enable);

    void PatchJailAuras();
    void JailPlayer(Player* player);
    void ParolePlayer(Player* player);

    uint32 GetTotalReports(ObjectGuid guid);
    float GetAverage(ObjectGuid guid);
    uint32 GetTypeReports(ObjectGuid guid, ReportTypes type);
    [[nodiscard]] const char* GetReportNameFromReportType(ReportTypes reportType) const;

    void AnticheatGlobalCommand(ChatHandler* handler);
    void AnticheatDeleteCommand(ObjectGuid guid);
    void AnticheatPurgeCommand(ChatHandler* handler);

    void LoadConfig();

    [[nodiscard]] bool IsEnabled() const { return m_enabled; }
    [[nodiscard]] bool IsEnabledOnGmAccounts() const { return m_enabledOnGmAccounts; }
    [[nodiscard]] bool HasExemptCastSpells() const { return !m_exemptCastSpellIds.empty(); }
    [[nodiscard]] bool IsLoginMessageEnabled() const { return m_loginMessage; }
    [[nodiscard]] uint32 GetSaveReportsTime() const { return m_saveReportsTime; }
    [[nodiscard]] uint32 GetResetDays() const { return m_resetDays; }

    AnticheatPlayersDataMap m_Players;

private:
    void SyncExpectedMoveFlags(Player* player, AnticheatData& data);
    [[nodiscard]] bool IsOnValidTransport(Player* player, MovementInfo const& movementInfo) const;
    [[nodiscard]] bool HasAnyExemptAura(Player* player) const;

    // 4 unified server-authority engines
    void CheckMovement(Player* player, MovementInfo const& movementInfo, uint32 opcode, AnticheatData& data, uint32 nowMs, bool canTeleport, LiquidStatus liquidStatus);
    void CheckAuthority(Player* player, MovementInfo const& movementInfo, uint32 opcode, AnticheatData& data, uint32 nowMs, bool canTeleport, LiquidStatus liquidStatus);
    void CheckKnockback(Player* player, MovementInfo const& movementInfo, uint32 opcode, AnticheatData& data, uint32 nowMs);
    void CheckTerrain(Player* player, MovementInfo const& movementInfo, uint32 opcode, AnticheatData& data, bool canTeleport, LiquidStatus liquidStatus);
    void CheckBGStart(Player* player, MovementInfo const& movementInfo, AnticheatData& data);

    void BuildReport(Player* player, ReportTypes category, char const* reason, std::string const& detail = "", bool critical = false, AnticheatData* dataPtr = nullptr);
    void SendGMReport(Player* player, AnticheatData const& data, ReportTypes category, char const* reason, std::string const& detail, bool critical);

    // Global settings
    bool m_enabled = false;
    bool m_enabledOnGmAccounts = false;
    bool m_loginMessage = true;
    uint32 m_saveReportsTime = 601;
    uint32 m_resetDays = 1;

    // 4 merged detection categories
    bool m_detectMovement = true;
    bool m_detectAuthority = true;
    bool m_detectKnockback = true;
    bool m_detectTerrain = true;

    // Tuning & 2 merged alert frequencies
    float m_speedAllowedMultiplier = 1.04f;
    uint32 m_alertFreqNormal = 5;
    uint32 m_alertFreqCritical = 1;
    bool m_alertBroadcastAll = false;

    // Cumulative punishment thresholds (0 = disabled)
    uint32 m_reportsForKick = 10;
    uint32 m_reportsForJail = 50;
    uint32 m_reportsForBan = 70;
    bool m_announceKick = true;
    bool m_announceJail = true;
    bool m_announceBan = true;

    // Single aura exemption list + instant cast spell exemption list
    std::vector<uint32> m_exemptAuraIds;
    std::vector<uint32> m_exemptCastSpellIds;
};

#define sAnticheatMgr AnticheatMgr::instance()

#endif
