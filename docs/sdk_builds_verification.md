# SDK dump vs live measurements — build verification, 2026-12-03

Source under test: https://github.com/InsideExploit/rob-run-sdk (one folder per Steam build,
il2cppdumper output, Unity 6000.3.x). Repo commit SHAs:
26866884 -> 86baa8e73241794b4adde64c1fe6c8085c321f65
27059819 -> 5a7f8f4e74a6430b4c03feff1556991a92e7aff3  (2026-12-01, 6000.3.18f1)
27093471 -> 6998d5bdb3c3ebe7df088900be3255086bd42429  (2026-12-02 17:42, 6000.3.29f1)
27096853 -> 8f0b05eabb114c1a50b9a2ed54ffeb35a0efa9a6  (2026-12-02 21:23, 6000.3.29f1)

Field offsets of the chain classes are BYTE-IDENTICAL between 27093471 and 27096853
(same TypeDefIndexes: Game 29399, GameModel 29400, WorldEntitiesModel 3345,
BattleCharacterModel 4319, BattleEntitiesModel 5516, BattleModel 5526) and identical
to 27059819 everywhere except:

| offset | 27059819 | 27093471 | 27096853 | our profile (owner, 26866884) |
|---|---|---|---|---|
| Game.<GameModel>k__BackingField | 0xE0 | 0xD8 | 0xD8 | 0xD8 |
| GameModel._battleModel | 0x10 | 0x10 | 0x10 | 0x10 |
| BattleModel.<BattleEntitiesModel>k__BackingField | 0x90 | 0x90 | 0x90 | 0x90 |
| BattleModel.<BattleCameraModel>k__BackingField | 0x358 | 0x358 | 0x358 | 0x358 |
| BattleEntitiesModel._models | 0x50 | 0x50 | 0x50 | 0x28 stale, live-measured 0x50 |
| BattleEntitiesModel._worldEntitiesModel | 0x60 | 0x60 | 0x60 | 0x60 |
| WorldEntitiesModel._battleCharacters | 0x18 | 0x18 | 0x18 | 0x18 |
| WorldEntitiesModel._notSpawnedBattleCharacters | 0x10 | 0x10 | 0x10 | (was mis-picked on 2026-12-03 run) |
| BattleCharacterModel.Id | 0x38 | 0x38 | 0x38 | 0x38 |
| BattleCharacterModel.Transform (ITransformModel at +0x58) | 0x58 | 0x58 | 0x58 | 0x58 |
| BattleCharacterModel.IsDead | 0xF0 | 0xF0 | 0xF0 | 0xF0 |
| BattleCharacterModel.SkeletonModel | 0x138 | 0x138 | 0x138 | 0x138 |

Live measurements on the owner's machine 2026-12-03 (build self-updated 2026-12-02/03,
GameAssembly.dll 148396544 B sha256 66b144c2c001...; matches the Dec-2 SDK family,
NOT 27059819's Game.GameModel offset candidate):
  battle_entities_models measured = 0x50 (matches all four dumps)
  battle_entities_world measured  = 0x60 (matches, printed "already this build")
  battle_model_entities measured  = 0x90 (live: "[field] BattleModel.<BattleEntitiesModel>k__BackingField = 0x90")
  BattleEntitiesModel 29 instance fields decoded and match the committed UC snippet 1:1
  WorldEntitiesModel._battleCharacters is the roster dict the chain wants
  (_notSpawnedBattleCharacters at 0x10 is a DIFFERENT dict; patch rule fixed in a411fdb).

Conclusion: the compiled-in owner profile chain (0xD8/0x10/0x90/0x60/0x358/0x18) is the
CURRENT build's layout. The only stale entry is battle_entities_models (profile 0x28),
which the runtime discovery rewrites to 0x50 via the 'models' name rule.
Open risk: if the owner's game turns out to be 27059819 (Dec 1), the first chain hop
needs game_game_model=0xE0 instead of 0xD8; resolve_chain fails at "Game.GameModel"
with no read garbage, and the fix is one offset. Not expected: the update was observed
on 2026-12-03, i.e. at/after the Dec-2 21:23 publish.

Note: the UC dump of BattleEntitiesModel (TypeDefIndex 5509, pasted 2026-12-03) matches
NO dump in this SDK (26866884=5517, 27059819=5522, 27093471/27096853=5516). Its field
offsets agree with the live measurements anyway, so the class layout is stable across
all known builds; keep it as unverified reference only.
