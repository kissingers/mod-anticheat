DROP TABLE IF EXISTS `daily_players_reports`;
CREATE TABLE IF NOT EXISTS `daily_players_reports` (
  `guid` int(10) unsigned NOT NULL DEFAULT '0',
  `creation_time` int(10) unsigned NOT NULL DEFAULT '0',
  `average` float NOT NULL DEFAULT '0',
  `total_reports` bigint(20) unsigned NOT NULL DEFAULT '0',
  `movement_reports` bigint(20) unsigned NOT NULL DEFAULT '0',
  `authority_reports` bigint(20) unsigned NOT NULL DEFAULT '0',
  `knockback_reports` bigint(20) unsigned NOT NULL DEFAULT '0',
  `terrain_reports` bigint(20) unsigned NOT NULL DEFAULT '0',
  `kick_count` int(10) unsigned NOT NULL DEFAULT '0',
  `jail_count` int(10) unsigned NOT NULL DEFAULT '0',
  `ban_count` int(10) unsigned NOT NULL DEFAULT '0',
  PRIMARY KEY (`guid`)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

DROP TABLE IF EXISTS `players_reports_status`;
CREATE TABLE IF NOT EXISTS `players_reports_status` (
  `guid` int(10) unsigned NOT NULL DEFAULT '0',
  `creation_time` int(10) unsigned NOT NULL DEFAULT '0',
  `average` float NOT NULL DEFAULT '0',
  `total_reports` bigint(20) unsigned NOT NULL DEFAULT '0',
  `movement_reports` bigint(20) unsigned NOT NULL DEFAULT '0',
  `authority_reports` bigint(20) unsigned NOT NULL DEFAULT '0',
  `knockback_reports` bigint(20) unsigned NOT NULL DEFAULT '0',
  `terrain_reports` bigint(20) unsigned NOT NULL DEFAULT '0',
  `kick_count` int(10) unsigned NOT NULL DEFAULT '0',
  `jail_count` int(10) unsigned NOT NULL DEFAULT '0',
  `ban_count` int(10) unsigned NOT NULL DEFAULT '0',
  PRIMARY KEY (`guid`)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;
