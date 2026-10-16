// Copyright Epic Games, Inc. All Rights Reserved.

#include "Misc/AutomationTest.h"

#include "RoadNetworkRebuilder.h"
#include "ZoneGraphTypes.h"

#if WITH_DEV_AUTOMATION_TESTS

namespace ZoneGraphRoadNetworkRebuilderTest
{
	/** 造一个正 n 边形路口，所有点共用同一份 lane profile，SlotTypes 全为同一种约束。
	 *  点的朝向指向多边形内部，与 UZoneShapeComponent 的约定一致（见 ZoneGraphBuilder.cpp:399-400）。
	 *
	 *  bBidirectional 决定 profile 是“一进一出”还是“只有驶入”：
	 *  Tessellate 把源点上的 Forward 车道当作 SourceSlot、把目标点上的 Backward 车道当作 DestSlot
	 *  （ZoneShapeUtilities.cpp:1304-1309 与 :1470），所以双向 profile 才能形成连接。
	 *  项目里真实的 lane profile 也是这个形状，见 Config/DefaultPlugins.ini 的 “N↑+M↓” 系列。 */
	FZoneShapeSnapshot MakeRingIntersection(const int32 NumPoints, const float Radius, const FZoneLaneSlotType SlotType, const bool bBidirectional = true)
	{
		FZoneShapeSnapshot Snapshot;
		Snapshot.ShapeType = FZoneShapeType::Polygon;
		Snapshot.PolygonRoutingType = EZoneShapePolygonRoutingType::Arcs;

		for (int32 i = 0; i < NumPoints; i++)
		{
			const float Angle = 2.0f * PI * static_cast<float>(i) / static_cast<float>(NumPoints);
			const FVector Position(FMath::Cos(Angle) * Radius, FMath::Sin(Angle) * Radius, 0.0f);

			FZoneShapePoint Point(Position);
			Point.Type = FZoneShapePointType::LaneProfile;
			Point.SetRotationFromForwardAndUp(-Position.GetSafeNormal(), FVector::UpVector);
			Snapshot.Points.Add(Point);
		}

		FZoneLaneProfile Profile;
		FZoneLaneDesc InLane;
		InLane.Width = 350.0f;
		InLane.Direction = EZoneLaneDirection::Forward;
		Profile.Lanes.Add(InLane);

		if (bBidirectional)
		{
			FZoneLaneDesc OutLane;
			OutLane.Width = 350.0f;
			OutLane.Direction = EZoneLaneDirection::Backward;
			Profile.Lanes.Add(OutLane);
		}

		for (int32 i = 0; i < NumPoints; i++)
		{
			Snapshot.LaneProfiles.Add(Profile);

			FZoneLaneSlotTypesArray Slots;
			FSlotInfor Slot;
			// 逐个显式赋值。FSlotInfor 原本没有默认初始化器（已补上），这里仍写全，避免测试依赖默认值
			Slot.Type = SlotType;
			Slot.TangentScale = 1.0f;
			Slot.TurnThresholdAngle = 25.0f;
			Slot.EntryID = 0;
			Slot.SlotIndex = 0;
			Slots.LaneSlots.Add(Slot);
			Snapshot.SlotTypes.Add(Slots);
		}

		return Snapshot;
	}

	/** 校验 storage 内部自洽：区间指针不越界、索引有效、并行数组长度对齐。 */
	void CheckStorageConsistency(FAutomationTestBase& Test, const FZoneGraphStorage& Storage)
	{
		for (int32 i = 0; i < Storage.Lanes.Num(); i++)
		{
			const FZoneLaneData& Lane = Storage.Lanes[i];
			Test.TestTrue(FString::Printf(TEXT("lane %d 的点区间合法"), i),
				Lane.PointsBegin >= 0 && Lane.PointsBegin < Lane.PointsEnd && Lane.PointsEnd <= Storage.LanePoints.Num());
			Test.TestTrue(FString::Printf(TEXT("lane %d 的 link 区间合法"), i),
				Lane.LinksBegin >= 0 && Lane.LinksBegin <= Lane.LinksEnd && Lane.LinksEnd <= Storage.LaneLinks.Num());
			Test.TestTrue(FString::Printf(TEXT("lane %d 的 zone 索引合法"), i),
				Storage.Zones.IsValidIndex(Lane.ZoneIndex));
		}

		for (int32 i = 0; i < Storage.LaneLinks.Num(); i++)
		{
			Test.TestTrue(FString::Printf(TEXT("link %d 的目标车道合法"), i),
				Storage.Lanes.IsValidIndex(Storage.LaneLinks[i].DestLaneIndex));
		}

		Test.TestEqual(TEXT("LaneUpVectors 与 LanePoints 长度对齐"), Storage.LaneUpVectors.Num(), Storage.LanePoints.Num());
		Test.TestEqual(TEXT("LaneTangentVectors 与 LanePoints 长度对齐"), Storage.LaneTangentVectors.Num(), Storage.LanePoints.Num());
		Test.TestEqual(TEXT("LanePointProgressions 与 LanePoints 长度对齐"), Storage.LanePointProgressions.Num(), Storage.LanePoints.Num());
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRoadNetworkRebuilderEmptyTest,
	"ZoneGraph.RoadNetworkRebuilder.EmptyInputProducesEmptyStorage",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRoadNetworkRebuilderEmptyTest::RunTest(const FString& Parameters)
{
	FZoneGraphStorage Storage;
	FRoadNetworkRebuilder::Rebuild(TArray<FZoneShapeSnapshot>(), Storage);

	TestEqual(TEXT("空输入不产生 zone"), Storage.Zones.Num(), 0);
	TestEqual(TEXT("空输入不产生 lane"), Storage.Lanes.Num(), 0);
	TestEqual(TEXT("空输入不产生 link"), Storage.LaneLinks.Num(), 0);
	TestTrue(TEXT("空输入的包围盒无效"), Storage.Bounds.IsValid == 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRoadNetworkRebuilderRingTest,
	"ZoneGraph.RoadNetworkRebuilder.RingProducesConsistentStorage",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRoadNetworkRebuilderRingTest::RunTest(const FString& Parameters)
{
	TArray<FZoneShapeSnapshot> Snapshots;
	Snapshots.Add(ZoneGraphRoadNetworkRebuilderTest::MakeRingIntersection(4, 1000.0f, FZoneLaneSlotType::Straight));

	FZoneGraphStorage Storage;
	FRoadNetworkRebuilder::Rebuild(Snapshots, Storage);

	TestEqual(TEXT("一个形状产生一个 zone"), Storage.Zones.Num(), 1);
	// 正方形四边形的四个入口在 Straight 约束下各自只连几何上正对的那条对边，共 4 条连接车道。
	// 若这个数字变了，说明 ConnectionFilter 的几何判定或 bConnectEvently 的均摊行为与预期不符。
	TestEqual(TEXT("4 点路口 Straight 约束下产生 4 条连接车道"), Storage.Lanes.Num(), 4);
	TestTrue(TEXT("包围盒有效"), Storage.Bounds.IsValid != 0);

	ZoneGraphRoadNetworkRebuilderTest::CheckStorageConsistency(*this, Storage);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRoadNetworkRebuilderForwardOnlyProfileTest,
	"ZoneGraph.RoadNetworkRebuilder.ForwardOnlyProfileProducesNoConnection",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRoadNetworkRebuilderForwardOnlyProfileTest::RunTest(const FString& Parameters)
{
	// 只有驶入车道的 profile 不能充当目标：Tessellate 要求目标点上有 Backward 车道才会生成 DestSlot。
	// 这是 ZoneGraph 的模型约束而非缺陷（实际路网里的单行道就是这种配置），固化成测试以免日后误判为重建器 bug。
	TArray<FZoneShapeSnapshot> Snapshots;
	Snapshots.Add(ZoneGraphRoadNetworkRebuilderTest::MakeRingIntersection(4, 1000.0f, FZoneLaneSlotType::Straight, /*bBidirectional=*/false));

	FZoneGraphStorage Storage;
	FRoadNetworkRebuilder::Rebuild(Snapshots, Storage);

	TestEqual(TEXT("仍会产生 zone"), Storage.Zones.Num(), 1);
	TestEqual(TEXT("但没有任何连接车道"), Storage.Lanes.Num(), 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRoadNetworkRebuilderSkipEmptySlotTypesTest,
	"ZoneGraph.RoadNetworkRebuilder.ShapeWithEmptySlotTypesIsSkipped",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRoadNetworkRebuilderSkipEmptySlotTypesTest::RunTest(const FString& Parameters)
{
	TArray<FZoneShapeSnapshot> Snapshots;
	Snapshots.Add(ZoneGraphRoadNetworkRebuilderTest::MakeRingIntersection(4, 1000.0f, FZoneLaneSlotType::Straight));
	Snapshots.Add(ZoneGraphRoadNetworkRebuilderTest::MakeRingIntersection(4, 3000.0f, FZoneLaneSlotType::Straight));
	Snapshots[1].SlotTypes.Reset();		// 无 SlotTypes 的形状在烘焙时整块跳过

	FZoneGraphStorage Storage;
	FRoadNetworkRebuilder::Rebuild(Snapshots, Storage);

	TestEqual(TEXT("空 SlotTypes 的形状不产生 zone"), Storage.Zones.Num(), 1);
	TestEqual(TEXT("有效形状仍照常产生车道"), Storage.Lanes.Num(), 4);

	ZoneGraphRoadNetworkRebuilderTest::CheckStorageConsistency(*this, Storage);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRoadNetworkRebuilderDegenerateSplineTest,
	"ZoneGraph.RoadNetworkRebuilder.DegenerateSplineSnapshotIsSkipped",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRoadNetworkRebuilderDegenerateSplineTest::RunTest(const FString& Parameters)
{
	// 点数为 0 或 1 的 spline 快照会让 TessellateSplineShape 内部越界：
	// FlattenSplineSegments 第一件事就是取 Points[0]（ZoneShapeUtilities.cpp:634），
	// CalculateEdgeNormals 还要求 Points.Num() > 1（:716）。
	// 重建是运行时入口、输入将来来自存档或编辑模型，必须自己拦住退化输入。
	FZoneShapeSnapshot Degenerate;
	Degenerate.ShapeType = FZoneShapeType::Spline;
	Degenerate.LaneProfiles.AddDefaulted();

	TArray<FZoneShapeSnapshot> Snapshots;
	Snapshots.Add(Degenerate);

	FZoneGraphStorage EmptyPointStorage;
	FRoadNetworkRebuilder::Rebuild(Snapshots, EmptyPointStorage);
	TestEqual(TEXT("零点 spline 不产生 zone"), EmptyPointStorage.Zones.Num(), 0);

	Snapshots[0].Points.Add(FZoneShapePoint(FVector::ZeroVector));
	Snapshots[0].AdjustedPoints.Add(FZoneShapePoint(FVector::ZeroVector));

	FZoneGraphStorage SinglePointStorage;
	FRoadNetworkRebuilder::Rebuild(Snapshots, SinglePointStorage);
	TestEqual(TEXT("单点 spline 不产生 zone"), SinglePointStorage.Zones.Num(), 0);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRoadNetworkRebuilderConstraintDrivesResultTest,
	"ZoneGraph.RoadNetworkRebuilder.ChangingSlotConstraintChangesResult",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRoadNetworkRebuilderConstraintDrivesResultTest::RunTest(const FString& Parameters)
{
	// 编辑链路依赖的因果关系：改 SlotTypes 里的约束 → 重建 → 结果（TurnType 与连接拓扑）随之改变。
	// UI 上「改转向后重建」之所以成立，靠的就是这一条。

	auto BuildWithConstraint = [](const FZoneLaneSlotType SlotType, FZoneGraphStorage& OutStorage)
	{
		TArray<FZoneShapeSnapshot> Snapshots;
		Snapshots.Add(ZoneGraphRoadNetworkRebuilderTest::MakeRingIntersection(4, 1000.0f, SlotType));
		FRoadNetworkRebuilder::Rebuild(Snapshots, OutStorage);
	};

	FZoneGraphStorage StraightStorage;
	BuildWithConstraint(FZoneLaneSlotType::Straight, StraightStorage);

	FZoneGraphStorage LeftStorage;
	BuildWithConstraint(FZoneLaneSlotType::LeftTurn, LeftStorage);

	TestTrue(TEXT("两种约束都产生车道"), StraightStorage.Lanes.Num() > 0 && LeftStorage.Lanes.Num() > 0);

	auto CollectTurnTypes = [](const FZoneGraphStorage& Storage)
	{
		TSet<FZoneLaneSlotType> Types;
		for (const FZoneLaneData& Lane : Storage.Lanes)
		{
			Types.Add(Lane.TurnType);
		}
		return Types;
	};

	const TSet<FZoneLaneSlotType> StraightTypes = CollectTurnTypes(StraightStorage);
	const TSet<FZoneLaneSlotType> LeftTypes = CollectTurnTypes(LeftStorage);

	TestTrue(TEXT("Straight 约束产出 Straight 转向"), StraightTypes.Contains(FZoneLaneSlotType::Straight));
	TestTrue(TEXT("LeftTurn 约束产出 LeftTurn 转向"), LeftTypes.Contains(FZoneLaneSlotType::LeftTurn));
	TestTrue(TEXT("换约束确实换出了不同结果"),
		LeftTypes.Difference(StraightTypes).Num() > 0 || StraightTypes.Difference(LeftTypes).Num() > 0);

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
