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

#include "Config.h"
#include "Spell.h"
#include "AnticheatMgr.h"
#include "Object.h"
#include "AccountMgr.h"
#include "Chat.h"
#include "Player.h"
#include "Timer.h"
#include "GameTime.h"
#include "WorldSessionMgr.h"

Seconds resetTime = 0s;
Seconds lastIterationPlayer = GameTime::GetUptime() + 30s; //TODO: change 30 secs static to a configurable option

class AnticheatPlayerScript : public PlayerScript
{
public:
    AnticheatPlayerScript() : PlayerScript("AnticheatPlayerScript", {
        PLAYERHOOK_ON_LOGOUT,
        PLAYERHOOK_ON_LOGIN,
        PLAYERHOOK_ON_SPELL_CAST,
        PLAYERHOOK_ON_BEFORE_TELEPORT,
        PLAYERHOOK_ON_MAP_CHANGED,
        PLAYERHOOK_ANTICHEAT_SET_UNDER_ACK_MOUNT,
        PLAYERHOOK_ANTICHEAT_SET_ROOT_ACK_UPD
    }) { }

    void OnPlayerLogout(Player* player) override
    {
        sAnticheatMgr->HandlePlayerLogout(player);
    }

    void OnPlayerLogin(Player* player) override
    {
        sAnticheatMgr->HandlePlayerLogin(player);

        if (sAnticheatMgr->IsLoginMessageEnabled())
            ChatHandler(player->GetSession()).PSendSysMessage("本服务器已启用反外挂模块。");
    }

    // 例外使用白名单内技能导致的误判，遍历配置白名单，命中则给予短时效宽限
    void OnPlayerSpellCast(Player* player, Spell* spell, bool /*skipCheck*/) override
    {
        if (!sAnticheatMgr->IsEnabled() || !sAnticheatMgr->HasExemptCastSpells() || !player || !spell || !spell->GetSpellInfo())
            return;

        sAnticheatMgr->HandlePlayerSpellCast(player, spell->GetSpellInfo()->Id);
    }

    bool OnPlayerBeforeTeleport(Player* player, uint32 /*mapid*/, float /*x*/, float /*y*/, float /*z*/, float /*orientation*/, uint32 /*options*/, Unit* /*target*/) override
    {
        if (player && sAnticheatMgr->IsEnabled())
            sAnticheatMgr->HandlePlayerBeforeTeleport(player);
        return true;
    }

    void OnPlayerMapChanged(Player* player) override
    {
        if (player && sAnticheatMgr->IsEnabled())
            sAnticheatMgr->HandlePlayerMapChanged(player);
    }

    void AnticheatSetUnderACKmount(Player* player) override
    {
        if (player && sAnticheatMgr->IsEnabled())
            sAnticheatMgr->HandlePlayerUnderAckMount(player);
    }

    void AnticheatSetRootACKUpd(Player* player) override
    {
        if (player && sAnticheatMgr->IsEnabled())
            sAnticheatMgr->HandlePlayerRootApplied(player);
    }
};

class AnticheatWorldScript : public WorldScript
{
public:
    AnticheatWorldScript() : WorldScript("AnticheatWorldScript", { WORLDHOOK_ON_UPDATE, WORLDHOOK_ON_AFTER_CONFIG_LOAD }) { }

    void OnUpdate(uint32 /* diff */) override // unusued parameter
    {
        if (GameTime::GetGameTime() > resetTime)
        {
            LOG_INFO("module", "Anticheat: Resetting daily report states.");
            sAnticheatMgr->ResetDailyReportStates();
            UpdateReportResetTime();
            LOG_INFO("module", "Anticheat: Next daily report reset: {}", Acore::Time::TimeToHumanReadable(resetTime));
        }

        if (GameTime::GetUptime() > lastIterationPlayer)
        {
            lastIterationPlayer = GameTime::GetUptime() + Seconds(sAnticheatMgr->GetSaveReportsTime());

            uint32 savedCount = 0;
            WorldSessionMgr::SessionMap const& sessionMap = sWorldSessionMgr->GetAllSessions();
            for (WorldSessionMgr::SessionMap::const_iterator itr = sessionMap.begin(); itr != sessionMap.end(); ++itr)
                if (Player* plr = itr->second->GetPlayer())
                    if (sAnticheatMgr->SavePlayerData(plr, true))
                        ++savedCount;

            if (savedCount > 0)
                LOG_INFO("module", "Saving reports for {} updated players.", savedCount);
        }
    }

    void OnAfterConfigLoad(bool /* reload */) override // unusued parameter
    {
        sAnticheatMgr->LoadConfig(); //  执行新加的配置初始化
        LOG_INFO("module", "AnticheatModule Loaded.");
    }

    void UpdateReportResetTime()
    {
        resetTime = Seconds(Acore::Time::GetNextTimeWithDayAndHour(-1, 6));
    }
};

class AnticheatMovementHandlerScript : public MovementHandlerScript
{
public:
    AnticheatMovementHandlerScript() : MovementHandlerScript("AnticheatMovementHandlerScript", { MOVEMENTHOOK_ON_PLAYER_MOVE }) { }

    void OnPlayerMove(Player* player, MovementInfo mi, uint32 opcode) override
    {
        if (sAnticheatMgr->IsEnabled() && (!player->GetSession()->IsGMAccount() || sAnticheatMgr->IsEnabledOnGmAccounts()))
            sAnticheatMgr->StartHackDetection(player, mi, opcode);
    }
};

void startAnticheatScripts()
{
    new AnticheatWorldScript();
    new AnticheatPlayerScript();
    new AnticheatMovementHandlerScript();
}
