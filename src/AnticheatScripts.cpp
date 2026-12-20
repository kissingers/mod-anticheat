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
#include "Chat.h"
#include "GameTime.h"
#include "Log.h"
#include "Player.h"
#include "Spell.h"
#include "WorldSessionMgr.h"

static Seconds lastIterationPlayer = 0s;

class AnticheatPlayerScript : public PlayerScript
{
public:
    AnticheatPlayerScript() : PlayerScript("AnticheatPlayerScript", {
        PLAYERHOOK_ON_LOGOUT,
        PLAYERHOOK_ON_LOGIN,
        PLAYERHOOK_ON_SPELL_CAST,
        PLAYERHOOK_ON_BEFORE_TELEPORT,
        PLAYERHOOK_ON_MAP_CHANGED,
        PLAYERHOOK_ANTICHEAT_EVENT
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

    void AnticheatEvent(Player* player, uint8 eventType, uint32 moveFlag, bool enable, float vcos, float vsin, float speedXY, float speedZ) override
    {
        if (!player || !sAnticheatMgr->IsEnabled())
            return;

        switch (eventType)
        {
            case 0: sAnticheatMgr->HandlePlayerUnderAckMount(player); break;
            case 1: sAnticheatMgr->HandleServerMoveState(player, moveFlag, enable); break;
            case 2: sAnticheatMgr->HandlePlayerKnockback(player, vcos, vsin, speedXY, speedZ); break;
            default: break;
        }
    }
};

class AnticheatWorldScript : public WorldScript
{
public:
    AnticheatWorldScript() : WorldScript("AnticheatWorldScript", { WORLDHOOK_ON_UPDATE, WORLDHOOK_ON_AFTER_CONFIG_LOAD }) { }

    void OnUpdate(uint32 /*diff*/) override
    {
        if (GameTime::GetUptime() > lastIterationPlayer)
        {
            lastIterationPlayer = GameTime::GetUptime() + Seconds(sAnticheatMgr->GetSaveReportsTime());

            uint32 savedCount = 0;
            WorldSessionMgr::SessionMap const& sessionMap = sWorldSessionMgr->GetAllSessions();
            for (auto const& [id, session] : sessionMap)
                if (Player* plr = session->GetPlayer())
                    if (sAnticheatMgr->SavePlayerData(plr, true))
                        ++savedCount;

            if (savedCount > 0)
                LOG_INFO("module", "Saving reports for {} updated players.", savedCount);
        }
    }

    void OnAfterConfigLoad(bool reload) override
    {
        sAnticheatMgr->LoadConfig();
        if (!reload)
            lastIterationPlayer = GameTime::GetUptime() + Seconds(sAnticheatMgr->GetSaveReportsTime());
        LOG_INFO("module", "AnticheatModule (server-auth) Loaded.");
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
