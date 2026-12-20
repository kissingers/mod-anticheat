CREATE TABLE IF NOT EXISTS `模块_反外挂` (
  `guid` int(10) unsigned NOT NULL DEFAULT '0',
  `首次违规时间` int(10) unsigned NOT NULL DEFAULT '0',
  `总违规次数` bigint(20) unsigned NOT NULL DEFAULT '0',
  `运动异常次数` bigint(20) unsigned NOT NULL DEFAULT '0',
  `状态异常次数` bigint(20) unsigned NOT NULL DEFAULT '0',
  `防击退次数` bigint(20) unsigned NOT NULL DEFAULT '0',
  `地形异常次数` bigint(20) unsigned NOT NULL DEFAULT '0',
  `踢出次数` int(10) unsigned NOT NULL DEFAULT '0',
  `监禁次数` int(10) unsigned NOT NULL DEFAULT '0',
  `封禁次数` int(10) unsigned NOT NULL DEFAULT '0',
  PRIMARY KEY (`guid`)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;
