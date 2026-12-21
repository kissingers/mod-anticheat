-- 服务端专用反外挂监禁标记（客户端无需任何 MPQ 补丁，无图标显示，玩家可移动）
-- 死亡/复活/跨图或远距传送/驱散/无敌/冰箱/章/闪现/竞技场/下线重启均不会消失，仅命令或脚本可移除
DELETE FROM `spell_dbc` WHERE `ID` = 99001;

INSERT INTO `spell_dbc` (
    `ID`, `DispelType`, `Mechanic`,
    `Attributes`, `AttributesEx`, `AttributesEx3`, `AttributesEx4`, `AttributesEx5`, `AttributesEx7`,
    `AuraInterruptFlags`, `CastingTimeIndex`, `ProcTypeMask`, `ProcCharges`,
    `DurationIndex`, `RangeIndex`, `EquippedItemClass`,
    `Effect_1`, `EffectDieSides_1`, `ImplicitTargetA_1`, `EffectAura_1`,
    `EffectChainAmplitude_1`, `EffectChainAmplitude_2`, `EffectChainAmplitude_3`,
    `SchoolMask`, `Name_Lang_enUS`, `Name_Lang_zhCN`
) VALUES (
    99001, 0, 0,
    2751463552, 268435456, 1048576, 2097152, 0, 0,
    0, 1, 0, 0,
    21, 6, -1,
    6, 1, 25, 4,
    1, 1, 1,
    1, 'Anticheat Jail Mark', '反外挂监禁标记'
);
