# BattleEntitiesModel field dump (UnknownCheats, pasted by owner 2026-12-03)

Provenance: user-pasted snippet from unknowncheats (thread unknown to this repo).
Self-reported as "maybe there is more there - do not know if it is old or new".

Verification against this build (GameAssembly.dll 148396544 B, sha256
66b144c2c0010d84bc2343a9f55e66e61db53eae8b986ebf4ce9360cc85ba401):
the dump's `_models` field offset is 0x50, and the overlay's own live
discovery on 2026-12-03 independently measured `chain.battle_entities_models = 0x50`
("BattleEntitiesModel._models : Dictionary`2"). One matching offset is a strong
marker, not a proof - treat every other offset in this dump as UNVERIFIED until a
live run reproduces it.

```
// Namespace: Game.Battle
[DefaultMember("Item")]
public class BattleEntitiesModel : IBattleEntitiesModel, IEnumerable<IEntityModel>, IEnumerable // TypeDefIndex: 5509
{
	private readonly PhysicsSceneModel _physicsSceneModel; // 0x10
	private readonly PlayerBattleModel _playerBattleModel; // 0x18
	private readonly InventoryModels _inventoryModels; // 0x20
	private readonly WorldSettingsOverrideModel _worldSettingsOverrideModel; // 0x28
	private readonly EntitiesParamsModel _entitiesParamsModel; // 0x30
	private readonly SettlementModel _settlementModel; // 0x38
	private readonly PhysicsBodiesModel _physicsBodiesModel; // 0x40
	private readonly LocationDescriptionEntitiesModel _locationDescriptionEntitiesModel; // 0x48
	private readonly Dictionary<int, IEntityModel> _models; // 0x50
	private readonly Dictionary<int, PlotModel> _plotsModels; // 0x58
	private readonly WorldEntitiesModel _worldEntitiesModel; // 0x60
	private readonly IReplicationGridLayers _replicationGridLayers; // 0x68
	private readonly Dictionary<LocationSecurityAlarmDescription, SecurityAlarmModel> _securityAlarmByDescription; // 0x70
	[CompilerGenerated]
	private readonly ReadOnlyDictionaryNonAlloc<LocationSecurityAlarmDescription, SecurityAlarmModel> <SecurityAlarmByDescription>k__BackingField; // 0x78
	private static Pool<TimelineSnapshotsData<GrenadeTimelineData>> _grenadeSnapshots; // 0x0
	private static Pool<TimelineExtrapolationsData<GrenadeTimelineData>> _grenadeExtrapolations; // 0x8
	private readonly ClientCharacterSlotsModel _characterSlotModel; // 0x80
	private readonly VehiclesClientModel _vehiclesModel; // 0x88
	private readonly LocationPlotSpotsModel _locationPlotSpotsModel; // 0x90
	private readonly LocationDescription _location; // 0x98
	private readonly SectorDescription _sector; // 0xA0
	private readonly SettlementBonusModel _settlementBonusModel; // 0xA8
	private readonly GlobalModel _globalModel; // 0xB0
	private readonly TimeModel _timeModel; // 0xB8
	private readonly DirtyCashModel _laptopDirtyCashModel; // 0xC0
	private readonly PlotGradeDescription _plotGrade; // 0xC8
	[CompilerGenerated] private PlayerEntityModel <Player>k__BackingField; // 0xD0
	[CompilerGenerated] private PlotEntityModel <SelfPlot>k__BackingField; // 0xD8
	[CompilerGenerated] private readonly ReadOnlyDictionaryNonAlloc<int, IEntityModel> <EntityModels>k__BackingField; // 0xE0
}
```

Chain-relevant fields: `_models` 0x50 (live-confirmed), `_worldEntitiesModel` 0x60
(declared type WorldEntitiesModel - this is what `chain.battle_entities_world`
should read; it used to be searched in BattleModel only, which could never match).
