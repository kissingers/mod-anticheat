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

#include "Language.h"
#include "ScriptMgr.h"
#include "ObjectMgr.h"
#include "Chat.h"
#include "AnticheatMgr.h"
#include "Player.h"
#include "DatabaseEnv.h"

#if AC_COMPILER == AC_COMPILER_GNU
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif

using namespace Acore::ChatCommands;

class anticheat_commandscript : public CommandScript
{
public:
    anticheat_commandscript() : CommandScript("anticheat_commandscript") { }

    std::vector<ChatCommand> GetCommands() const override
    {
        static std::vector<ChatCommand> anticheatCommandTable =
        {
            { "global",  HandleAntiCheatGlobalCommand,  SEC_GAMEMASTER,     Console::Yes },
            { "player",  HandleAntiCheatPlayerCommand,  SEC_GAMEMASTER,     Console::Yes },
            { "delete",  HandleAntiCheatDeleteCommand,  SEC_ADMINISTRATOR,  Console::Yes },
            { "jail",    HandleAnticheatJailCommand,    SEC_GAMEMASTER,     Console::Yes },
            { "parole",  HandleAnticheatParoleCommand,  SEC_ADMINISTRATOR,  Console::Yes },
            { "purge",   HandleAntiCheatPurgeCommand,   SEC_ADMINISTRATOR,  Console::Yes },
            { "warn",    HandleAnticheatWarnCommand,    SEC_GAMEMASTER,     Console::Yes }
        };

        static std::vector<ChatCommand> commandTable =
        {
            { "anticheat",  anticheatCommandTable },
        };

        return commandTable;
    }

    static Optional<PlayerIdentifier> TrySolvePlayer(ChatHandler* handler, Optional<PlayerIdentifier> player)
    {
        if (!player)
            player = PlayerIdentifier::FromTarget(handler);

        if (!player || !player->IsConnected())
        {
            handler->SendSysMessage(LANG_PLAYER_NOT_FOUND);
            handler->SetSentErrorMessage(true);
            return std::nullopt;
        }

        return player;
    }

    static bool HandleAnticheatWarnCommand(ChatHandler* handler, Optional<PlayerIdentifier> player)
    {
        if (!sAnticheatMgr->IsEnabled())
            return false;

        player = TrySolvePlayer(handler, player);
        if (!player)
            return false;

        ChatHandler(player->GetConnectedPlayer()->GetSession()).SendSysMessage("The anticheat system has reported several times that you may be cheating. You will be monitored to confirm if this is accurate.");
        return true;
    }

    static bool HandleAnticheatJailCommand(ChatHandler* handler, Optional<PlayerIdentifier> player)
    {
        if (!sAnticheatMgr->IsEnabled())
            return false;

        player = TrySolvePlayer(handler, player);
        if (!player)
            return false;

        Player* pTarget = player->GetConnectedPlayer();

        // teleport GM to jail.
        if (!handler->IsConsole())
            handler->GetSession()->GetPlayer()->TeleportTo(1, 16227.80f, 16403.01f, -64.38f, 3.51117f);

        sAnticheatMgr->JailPlayer(pTarget);
        return true;
    }

    static bool HandleAnticheatParoleCommand(ChatHandler* handler, Optional<PlayerIdentifier> player)
    {
        if (!sAnticheatMgr->IsEnabled())
            return false;

        player = TrySolvePlayer(handler, player);
        if (!player)
            return false;

        sAnticheatMgr->ParolePlayer(player->GetConnectedPlayer());
        return true;
    }

    static bool HandleAntiCheatDeleteCommand(ChatHandler* handler, Optional<PlayerIdentifier> player)
    {
        if (!sAnticheatMgr->IsEnabled())
            return false;

        player = TrySolvePlayer(handler, player);
        if (!player)
            return false;

        sAnticheatMgr->AnticheatDeleteCommand(player->GetGUID());
        handler->PSendSysMessage("已清理玩家 {} 的反外挂记录（模块_反外挂）。", handler->playerLink(player->GetName()));
        return true;
    }

    static bool HandleAntiCheatPlayerCommand(ChatHandler* handler, Optional<PlayerIdentifier> player)
    {
        if (!sAnticheatMgr->IsEnabled())
            return false;

        player = TrySolvePlayer(handler, player);
        if (!player)
            return false;

        if (Player* playerTarget = player->GetConnectedPlayer())
        {
            ObjectGuid guid = player->GetGUID();
            uint32 latency = playerTarget->GetSession()->GetLatency();

            const char* lineTemplate_u;
            const char* lineTemplate_s;
            const char* lineSeparator;
            const char* playerInformationTemplate;
            const char* ipAndLatencyTemplate;
            const char* banAndReasonTemplate;
            const char* averageTotalTemplate;
            if (handler->IsConsole())
            {
                lineTemplate_u = "{} Reports: {}";
                lineTemplate_s = "{}: {}";
                lineSeparator = "-----------------------------------------------------------------";
                playerInformationTemplate = "Information about player {}";
                ipAndLatencyTemplate = "IP Address: {} || Latency {} ms";
                banAndReasonTemplate = "Ban by: {} || Ban Reason: {}";
                averageTotalTemplate = "Average: {} || Total Reports: {}";
            }
            else
            {
                lineTemplate_u = "|cffff0000{} Reports:|cffffff00 {}";
                lineTemplate_s = "|cffff0000{}:|cffffff00 {}";
                lineSeparator = "|cFFFFA500-----------------------------------------------------------------";
                playerInformationTemplate = "|cFF20B2AAInformation about player:|cffffff00 {}";
                ipAndLatencyTemplate = "|cffff0000IP Address: |cffffff00{} |cffff0000Latency |cffffff00{} ms";
                banAndReasonTemplate = "|cffff0000Ban by:|cffffff00 {} |cffff0000Ban Reason:|cffffff00 {}";
                averageTotalTemplate = "|cffff0000Average: |cffffff00{} |cffff0000Total Reports:|cffffff00 {}";
            }

            handler->PSendSysMessage(lineSeparator);
            handler->PSendSysMessage(playerInformationTemplate, handler->playerLink(player->GetName()));
            handler->PSendSysMessage(ipAndLatencyTemplate, playerTarget->GetSession()->GetRemoteAddress(), latency);

            //                                                       0            1           2
            QueryResult resultADB = LoginDatabase.Query("SELECT `unbandate`, `banreason`, `bannedby` FROM `account_banned` WHERE `id` = {} ORDER BY `bandate` ASC", playerTarget->GetSession()->GetAccountId());
            if (resultADB)
            {
                do
                {
                    Field* fields = resultADB->Fetch();
                    std::string startbanEnd = Acore::Time::TimeToTimestampStr(Seconds(fields[0].Get<uint64>()));
                    std::string bannedReason = fields[1].Get<std::string>();
                    std::string bannedBy = fields[2].Get<std::string>();
                    handler->PSendSysMessage(lineTemplate_s, "Account Previously Banned", "Yes");
                    handler->PSendSysMessage(lineTemplate_s, "Ban Ended", startbanEnd);
                    handler->PSendSysMessage(banAndReasonTemplate, bannedBy, bannedReason);
                } while (resultADB->NextRow());
            }
            else
            {
                handler->PSendSysMessage(lineTemplate_s, "Account Previously Banned", "No");
            }

            //                                                           0            1           2
            QueryResult resultCDB = CharacterDatabase.Query("SELECT `unbandate`, `banreason`, `bannedby` FROM `character_banned` WHERE `guid` = {} ORDER BY `bandate` ASC;", playerTarget->GetGUID().GetCounter());
            if (resultCDB)
            {
                do
                {
                    Field* fields = resultCDB->Fetch();
                    std::string startbanEnd = Acore::Time::TimeToTimestampStr(Seconds(fields[0].Get<uint64>()));
                    std::string bannedReason = fields[1].Get<std::string>();
                    std::string bannedBy = fields[2].Get<std::string>();
                    handler->PSendSysMessage(lineTemplate_s, "Character Previously Banned", "Yes");
                    handler->PSendSysMessage(lineTemplate_s, "Ban Ended", startbanEnd);
                    handler->PSendSysMessage(banAndReasonTemplate, bannedBy, bannedReason);
                } while (resultCDB->NextRow());
            }
            else
            {
                handler->PSendSysMessage(lineTemplate_s, "Character Previously Banned", "No");
            }

            // If any row exists, then we consider "detected".
            if (CharacterDatabase.Query("SELECT TRUE FROM `account_data` WHERE `data` LIKE '%CastSpellByName%' AND `accountId` = {};", playerTarget->GetSession()->GetAccountId()))
            {
                handler->PSendSysMessage(lineTemplate_s, "Macro Requiring Lua Unlock Detected", "Yes");
            }
            else
            {
                handler->PSendSysMessage(lineTemplate_s, "Macro Requiring Lua Unlock Detected", "No");
            }

            float average = sAnticheatMgr->GetAverage(guid);
            uint32 total_reports = sAnticheatMgr->GetTotalReports(guid);

            handler->PSendSysMessage(averageTotalTemplate, average, total_reports);

            for (uint8 i = 0; i < MAX_REPORT_TYPES; ++i)
            {
                ReportTypes const cat = static_cast<ReportTypes>(i);
                if (uint32 count = sAnticheatMgr->GetTypeReports(guid, cat))
                    handler->PSendSysMessage(lineTemplate_u, sAnticheatMgr->GetReportNameFromReportType(cat), count);
            }

            if (auto it = sAnticheatMgr->m_Players.find(guid); it != sAnticheatMgr->m_Players.end())
            {
                if (uint32 kicks = it->second.GetKickCount())
                    handler->PSendSysMessage(lineTemplate_u, "自动踢出", kicks);
                if (uint32 jails = it->second.GetJailCount())
                    handler->PSendSysMessage(lineTemplate_u, "自动监禁", jails);
                if (uint32 bans = it->second.GetBanCount())
                    handler->PSendSysMessage(lineTemplate_u, "自动封禁", bans);
            }

            return true;
        }

        return false;
    }

    static bool HandleAntiCheatGlobalCommand(ChatHandler* handler)
    {
        if (!sAnticheatMgr->IsEnabled())
        {
            handler->PSendSysMessage("The Anticheat System is disabled.");
            return true;
        }

        sAnticheatMgr->AnticheatGlobalCommand(handler);

        return true;
    }

    static bool HandleAntiCheatPurgeCommand(ChatHandler* handler)
    {
        sAnticheatMgr->AnticheatPurgeCommand(handler);
        handler->PSendSysMessage("已清空反外挂记录表（模块_反外挂）。");
        return true;
    }
};

void AddSC_anticheat_commandscript()
{
    new anticheat_commandscript();
}
