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
#include "ObjectGuid.h"
#include "EventEmitter.h"
#include <unordered_map>

class Player;
class AnticheatData;

enum ReportTypes : uint8
{
    SPEED_HACK_REPORT = 0,
    FLY_HACK_REPORT = 1,
    WALK_WATER_HACK_REPORT = 2,
    JUMP_HACK_REPORT = 3,
    TELEPORT_PLANE_HACK_REPORT = 4,
    CLIMB_HACK_REPORT = 5,
    TELEPORT_HACK_REPORT = 6,
    IGNORE_CONTROL_REPORT = 7,
    ZAXIS_HACK_REPORT = 8,
    ANTISWIM_HACK_REPORT = 9,
    GRAVITY_HACK_REPORT = 10,
    ANTIKNOCK_BACK_HACK_REPORT = 11,
    NO_FALL_DAMAGE_HACK_REPORT = 12,
    OP_ACK_HACK_REPORT = 13
   // MAX_REPORT_TYPES
};

// GUID is the key.
typedef std::unordered_map<ObjectGuid, AnticheatData> AnticheatPlayersDataMap;

class AnticheatMgr
{
    AnticheatMgr();
    ~AnticheatMgr();

    public:
        static AnticheatMgr* instance()
        {
           static AnticheatMgr* instance = new AnticheatMgr();
           return instance;
        }

        EventEmitter<void(Player*, uint16)> OnReport;

        void DoToAllGMs(std::function<void(Player*)> exec);

        void StartHackDetection(Player* player, MovementInfo const& movementInfo, uint32 opcode);
        bool SavePlayerData(Player* player, bool onlyIfDirty = false);
        void SavePlayerDataDaily(Player* player);
        void HandlePlayerLogin(Player* player);
        void HandlePlayerLogout(Player* player);
        void HandlePlayerSpellCast(Player* player, uint32 spellId);
        void HandlePlayerBeforeTeleport(Player* player);
        void HandlePlayerMapChanged(Player* player);
        void HandlePlayerUnderAckMount(Player* player);
        void HandlePlayerRootApplied(Player* player);

        uint32 GetTotalReports(ObjectGuid guid);
        float GetAverage(ObjectGuid guid);
        uint32 GetTypeReports(ObjectGuid guid, ReportTypes type);

        [[nodiscard]] const char* GetReportNameFromReportType(ReportTypes reportType);

        void AnticheatGlobalCommand(ChatHandler* handler);
        void AnticheatDeleteCommand(ObjectGuid guid);
        void AnticheatPurgeCommand(ChatHandler* handler);
        void ResetDailyReportStates();

        // 增加配置文件读取,将LoadConfig()函数放在public中,因为AnticheatScripts.cpp中需要访问
        void LoadConfig();
 
        //为了避免误判，配置文件中可以设置一些光环和技能例外，使用这些技能不会触发检测
        void ParseSpellIds(const std::string& configStr, std::vector<uint32>& idList);
        std::vector<uint32> m_exemptSpeedAuraIds;
        std::vector<uint32> m_exemptFlyAuraIds;
        std::vector<uint32> m_exemptTeleportAuraIds;
        std::vector<uint32> m_exemptCastSpellIds;

        //为了跨class读写,从private改为public,因为AnticheatScripts.cpp中需要访问
        AnticheatPlayersDataMap m_Players;

        // Cached config flags to avoid per-packet hash lookups
        [[nodiscard]] bool IsEnabled() const { return m_enabled; }
        [[nodiscard]] bool IsEnabledOnGmAccounts() const { return m_enabledOnGmAccounts; }
        [[nodiscard]] bool HasExemptCastSpells() const { return !m_exemptCastSpellIds.empty(); }
        [[nodiscard]] bool IsLoginMessageEnabled() const { return m_loginMessage; }
        [[nodiscard]] uint32 GetSaveReportsTime() const { return m_saveReportsTime; }

private:
        void SpeedHackDetection(Player* player, AnticheatData& data, MovementInfo const& movementInfo, uint32 opcode, bool canTeleport, uint32 nowMs);
        void FlyHackDetection(Player* player, MovementInfo const& movementInfo, AnticheatData& data);
        void JumpHackDetection(Player* player, MovementInfo const& movementInfo, uint32 opcode, AnticheatData& data, bool moved2d);
        void TeleportPlaneHackDetection(Player* player, MovementInfo const& movementInfo, uint32 opcode, AnticheatData& data, uint8 liquidStatus, bool moved2d);
        void ClimbHackDetection(Player* player, MovementInfo const& movementInfo, uint32 opcode, AnticheatData& data);
        void TeleportHackDetection(Player* player, MovementInfo const& movementInfo, AnticheatData& data, uint32 nowMs);
        void IgnoreControlHackDetection(Player* player, MovementInfo const& movementInfo, uint32 opcode, AnticheatData& data, bool canTeleport, uint32 nowMs);
        void GravityHackDetection(Player* player, MovementInfo const& movementInfo, AnticheatData& data);
        void WalkOnWaterHackDetection(Player* player, MovementInfo const& movementInfo, AnticheatData& data, uint8 liquidStatus, bool moved2d);
        void ZAxisHackDetection(Player* player, MovementInfo const& movementInfo, AnticheatData& data, uint8 liquidStatus, bool moved2d);
        void AntiSwimHackDetection(Player* player, MovementInfo const& movementInfo, uint32 opcode, AnticheatData& data, uint8 liquidStatus);
        void AntiKnockBackHackDetection(Player* player, MovementInfo const& movementInfo, AnticheatData& data);
        void NoFallDamageDetection(Player* player, MovementInfo const& movementInfo, AnticheatData& data, uint8 liquidStatus);
        void BGreport(Player* player, MovementInfo const& movementInfo, AnticheatData& data);
        void BGStartExploit(Player* player, MovementInfo const& movementInfo, AnticheatData& data);
        void BuildReport(Player* player, ReportTypes reportType, Optional<MovementInfo> const& optMovementInfo, float speedRate = 0.0f, float clientSpeedRate = 0.0f, std::string const& extraInfo = "", AnticheatData* dataPtr = nullptr);
        bool MustCheckTempReports(ReportTypes type);
        void SendMiddleScreenGMMessage(std::string str);

        [[nodiscard]] uint32 GetAlertFrequencyConfigFromReportType(ReportTypes reportType) const;
        void BuildAndSendReportToIngameGameMasters(Player* player, AnticheatData const& data, ReportTypes reportType, Optional<MovementInfo> const& optMovementInfo, float speedRate = 0.0f, float clientSpeedRate = 0.0f, std::string const& extraInfo = "");

        [[nodiscard]] uint32 GetTeleportSkillCooldownDurationInMS(Player* player) const;
        [[nodiscard]] float GetTeleportSkillDistanceInYards(Player* player) const;
        [[nodiscard]] bool IsOnValidTransport(Player* player, MovementInfo const& movementInfo) const;

        // Cached configuration (refreshed in LoadConfig)
        bool m_enabled = true;
        bool m_enabledOnGmAccounts = false;
        bool m_loginMessage = true;
        uint32 m_saveReportsTime = 60;
        uint32 m_maxReportsForDailyReport = 70;
        bool m_detectSpeedHack = true;
        bool m_detectFlyHack = true;
        bool m_stricterFlyHackCheck = false;
        bool m_detectJumpHack = true;
        bool m_stricterDetectJumpHack = true;
        bool m_detectTelePlaneHack = true;
        bool m_detectClimbHack = true;
        bool m_detectTelePortHack = true;
        bool m_ignoreControlHack = true;
        bool m_detectGravityHack = true;
        bool m_detectWaterWalkHack = true;
        bool m_detectZaxisHack = true;
        bool m_antiSwimHack = true;
        bool m_antiKnockBack = true;
        bool m_noFallDamage = true;
        bool m_detectBGStartHack = true;
        float m_speedAllowedMultiplier = 1.08f;
        uint32 m_reportsForKick = 30;
        bool m_announceKick = false;
        uint32 m_reportsForJail = 50;
        bool m_announceJail = false;
        uint32 m_reportsForBan = 70;
        bool m_announceBan = false;
        uint32 m_alertFrequencies[OP_ACK_HACK_REPORT] = { 5, 5, 5, 5, 1, 5, 1, 5, 5, 5, 5, 1, 1 };
};

#define sAnticheatMgr AnticheatMgr::instance()

#endif
