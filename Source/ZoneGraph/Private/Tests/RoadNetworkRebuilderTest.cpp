// Copyright Epic Games, Inc. All Rights Reserved.

#include "Misc/AutomationTest.h"
#include "HAL/IConsoleManager.h"
#include "Misc/ScopeExit.h"
#include "Serialization/CustomVersion.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#include "Serialization/ObjectAndNameAsStringProxyArchive.h"

#include "RoadChannelizationSplitter.h"
#include "RoadNetworkRebuilder.h"
#include "ZoneGraphBuilder.h"
#include "ZoneGraphSettings.h"
#include "ZoneGraphTypes.h"
#include "ZoneShapeComponent.h"
#include "ZoneShapeUtilities.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

namespace ZoneGraphRoadNetworkRebuilderTest
{
	struct FBuilderTestAccess : FZoneGraphBuilder
	{
		using FZoneGraphBuilder::AppendShapeToZoneStorage;
	};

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
			Slot.SetPresetType(SlotType);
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

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRoadNetworkBuilderEmptySlotsTest,
	"ZoneGraph.RoadNetworkRebuilder.BuilderSkipsEmptySlotsSafely",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRoadNetworkBuilderEmptySlotsTest::RunTest(const FString& Parameters)
{
	UZoneShapeComponent* Shape = NewObject<UZoneShapeComponent>();
	Shape->SetShapeType(FZoneShapeType::Polygon);
	Shape->SlotTypes.Reset();

	FZoneGraphStorage Storage;
	TArray<FZoneShapeLaneInternalLink> InternalLinks;
	FZoneGraphBuildData BuildData;
	ZoneGraphRoadNetworkRebuilderTest::FBuilderTestAccess::AppendShapeToZoneStorage(
		*Shape, FMatrix::Identity, Storage, InternalLinks, &BuildData);

	TestEqual(TEXT("An empty polygon does not add a zone"), Storage.Zones.Num(), 0);
	TestEqual(TEXT("An empty polygon has no build mapping"), BuildData.ZoneShapeComponentBuildData.Num(), 0);

	Storage.Zones.AddDefaulted();
	ZoneGraphRoadNetworkRebuilderTest::FBuilderTestAccess::AppendShapeToZoneStorage(
		*Shape, FMatrix::Identity, Storage, InternalLinks, &BuildData);
	TestEqual(TEXT("Existing zones remain unchanged"), Storage.Zones.Num(), 1);
	TestEqual(TEXT("No invalid mapping is created after another zone"), BuildData.ZoneShapeComponentBuildData.Num(), 0);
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

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRoadNetworkRebuilderPublicationGuardTest,
	"ZoneGraph.RoadNetworkRebuilder.PublicationRejectsIncompleteSnapshots",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRoadNetworkRebuilderPublicationGuardTest::RunTest(const FString& Parameters)
{
	FZoneShapeSnapshot Snapshot = ZoneGraphRoadNetworkRebuilderTest::MakeRingIntersection(4, 1000.0f, FZoneLaneSlotType::Straight);
	Snapshot.ZoneIndex = 0;
	for (int32 PointIndex = 0; PointIndex < Snapshot.Points.Num(); ++PointIndex)
	{
		Snapshot.Points[PointIndex].TangentLength = Snapshot.LaneProfiles[PointIndex].GetLanesTotalWidth() * 0.5f;
	}
	Snapshot.AdjustedPoints = Snapshot.Points;

	TArray<FZoneShapeSnapshot> Snapshots;
	Snapshots.Add(Snapshot);
	FZoneGraphStorage Storage;
	const FZoneGraphDataHandle OriginalHandle(3, 5);
	Storage.DataHandle = OriginalHandle;
	FString Error;
	const bool bBuilt = FRoadNetworkRebuilder::TryRebuild(Snapshots, Storage, Error);
	TestTrue(FString::Printf(TEXT("Complete input builds successfully: %s"), *Error), bBuilt);
	if (!bBuilt || Storage.LanePoints.Num() == 0)
	{
		return false;
	}

	const int32 OriginalZoneCount = Storage.Zones.Num();
	const int32 OriginalLaneCount = Storage.Lanes.Num();
	const FVector OriginalFirstPoint = Storage.LanePoints[0];
	TestTrue(TEXT("Successful rebuild keeps the data handle"), Storage.DataHandle == OriginalHandle);

	auto ExpectRejected = [this, &Storage, &Error, OriginalZoneCount, OriginalLaneCount, OriginalFirstPoint, OriginalHandle]
		(const TCHAR* Description, const TArray<FZoneShapeSnapshot>& InvalidSnapshots)
	{
		TestFalse(Description, FRoadNetworkRebuilder::TryRebuild(InvalidSnapshots, Storage, Error));
		TestFalse(TEXT("Rejection provides a reason"), Error.IsEmpty());
		TestEqual(TEXT("Rejected rebuild preserves zone count"), Storage.Zones.Num(), OriginalZoneCount);
		TestEqual(TEXT("Rejected rebuild preserves lane count"), Storage.Lanes.Num(), OriginalLaneCount);
		TestTrue(TEXT("Rejected rebuild preserves handle"), Storage.DataHandle == OriginalHandle);
		TestTrue(TEXT("Rejected rebuild preserves lane geometry"),
			Storage.LanePoints.Num() > 0 && Storage.LanePoints[0].Equals(OriginalFirstPoint));
	};

	ExpectRejected(TEXT("Empty snapshots are rejected"), TArray<FZoneShapeSnapshot>());
	TArray<FZoneShapeSnapshot> InvalidSnapshots = Snapshots;
	InvalidSnapshots[0].AdjustedPoints.Reset();
	ExpectRejected(TEXT("Missing adjusted points are rejected"), InvalidSnapshots);
	InvalidSnapshots = Snapshots;
	InvalidSnapshots[0].ZoneIndex = INDEX_NONE;
	ExpectRejected(TEXT("Missing zone mapping is rejected"), InvalidSnapshots);
	InvalidSnapshots = Snapshots;
	InvalidSnapshots[0].SlotTypes[0].LaneSlots[0].AllowedTurns = 16;
	ExpectRejected(TEXT("Invalid active entry masks are rejected"), InvalidSnapshots);
	InvalidSnapshots = Snapshots;
	InvalidSnapshots[0].Points[0].TangentLength += 100.0f;
	ExpectRejected(TEXT("Stale profile geometry is rejected"), InvalidSnapshots);
	InvalidSnapshots = Snapshots;
	InvalidSnapshots.Add(Snapshot);
	InvalidSnapshots[1].ZoneIndex = 1;
	InvalidSnapshots[1].SlotTypes.Reset();
	ExpectRejected(TEXT("A skipped shape cannot publish a partial graph"), InvalidSnapshots);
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

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRoadNetworkRebuilderZeroLanePublicationTest,
	"ZoneGraph.RoadNetworkRebuilder.ZeroLanePublicationIsRejected",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRoadNetworkRebuilderZeroLanePublicationTest::RunTest(const FString& Parameters)
{
	FZoneShapeSnapshot CompleteSnapshot = ZoneGraphRoadNetworkRebuilderTest::MakeRingIntersection(4, 1000.0f, FZoneLaneSlotType::Straight);
	FZoneShapeSnapshot NoExitSnapshot = ZoneGraphRoadNetworkRebuilderTest::MakeRingIntersection(4, 1000.0f, FZoneLaneSlotType::Straight, false);
	for (FZoneShapeSnapshot* Snapshot : { &CompleteSnapshot, &NoExitSnapshot })
	{
		Snapshot->ZoneIndex = 0;
		for (int32 PointIndex = 0; PointIndex < Snapshot->Points.Num(); ++PointIndex)
		{
			Snapshot->Points[PointIndex].TangentLength = Snapshot->LaneProfiles[PointIndex].GetLanesTotalWidth() * 0.5f;
		}
		Snapshot->AdjustedPoints = Snapshot->Points;
	}

	TArray<FZoneShapeSnapshot> Snapshots;
	Snapshots.Add(CompleteSnapshot);
	FZoneGraphStorage Storage;
	const FZoneGraphDataHandle OriginalHandle(3, 5);
	Storage.DataHandle = OriginalHandle;
	FString Error;
	const bool bPublished = FRoadNetworkRebuilder::TryRebuild(Snapshots, Storage, Error);
	TestTrue(TEXT("A connected graph can be published"), bPublished);
	if (!bPublished || Storage.Lanes.IsEmpty() || Storage.LanePoints.IsEmpty())
	{
		AddError(TEXT("The initial graph must contain lanes and geometry"));
		return false;
	}
	const int32 OriginalLaneCount = Storage.Lanes.Num();
	const int32 OriginalLinkCount = Storage.LaneLinks.Num();
	const FVector OriginalFirstPoint = Storage.LanePoints[0];

	Snapshots[0] = NoExitSnapshot;
	TestFalse(TEXT("A complete snapshot with no outgoing lanes is rejected"), FRoadNetworkRebuilder::TryRebuild(Snapshots, Storage, Error));
	TestTrue(TEXT("Rejection provides a reason"), !Error.IsEmpty());
	TestEqual(TEXT("The previous lanes remain intact"), Storage.Lanes.Num(), OriginalLaneCount);
	TestEqual(TEXT("The previous links remain intact"), Storage.LaneLinks.Num(), OriginalLinkCount);
	TestTrue(TEXT("The previous geometry remains intact"), Storage.LanePoints.Num() > 0 && Storage.LanePoints[0].Equals(OriginalFirstPoint));
	TestTrue(TEXT("The data handle remains unchanged"), Storage.DataHandle == OriginalHandle);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRoadNetworkSnapshotProfileEditTest,
	"ZoneGraph.RoadNetworkRebuilder.ProfileEditUpdatesGeometryAndSlots",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRoadNetworkSnapshotProfileEditTest::RunTest(const FString& Parameters)
{
	FZoneShapeSnapshot Snapshot = ZoneGraphRoadNetworkRebuilderTest::MakeRingIntersection(4, 1000.0f, FZoneLaneSlotType::Straight);
	Snapshot.AdjustedPoints = Snapshot.Points;
	FZoneLaneProfile NewProfile = Snapshot.LaneProfiles[0];
	FZoneLaneDesc ExtraLane = NewProfile.Lanes[0];
	ExtraLane.Width = 500.0f;
	NewProfile.Lanes.Add(ExtraLane);
	const float ExpectedHalfWidth = NewProfile.GetLanesTotalWidth() * 0.5f;

	TestTrue(TEXT("A valid polygon entry accepts the profile"), Snapshot.SetLaneProfileForEntry(0, NewProfile));
	TestEqual(TEXT("Authored point width is updated"), Snapshot.Points[0].TangentLength, ExpectedHalfWidth);
	TestEqual(TEXT("Adjusted point width is updated"), Snapshot.AdjustedPoints[0].TangentLength, ExpectedHalfWidth);
	TestEqual(TEXT("New lanes do not invent constraints for missing slots"), Snapshot.SlotTypes[0].LaneSlots.Num(), 1);
	TestTrue(TEXT("A new incoming lane can be configured"), Snapshot.SetSlotTurnMaskForEntry(0, 1, 2));
	const FZoneLaneProfile OriginalProfile = Snapshot.LaneProfiles[1];
	TestTrue(TEXT("The profile can shrink"), Snapshot.SetLaneProfileForEntry(0, OriginalProfile));
	TestEqual(TEXT("Shrinking preserves inactive slot data"), Snapshot.SlotTypes[0].LaneSlots.Num(), 2);
	TestTrue(TEXT("The profile can expand again"), Snapshot.SetLaneProfileForEntry(0, NewProfile));
	TestEqual(TEXT("Expansion restores the previously configured slot"), Snapshot.SlotTypes[0].LaneSlots[1].AllowedTurns, 2);

	Snapshot.Points[1].bReverseLaneProfile = true;
	Snapshot.AdjustedPoints[1].bReverseLaneProfile = true;
	TestTrue(TEXT("A reversed entry accepts the profile"), Snapshot.SetLaneProfileForEntry(1, NewProfile));
	TestEqual(TEXT("Reversed slots use the effective direction"), Snapshot.SlotTypes[1].LaneSlots.Num(), 1);

	FZoneShapeSnapshot InvalidSnapshot = Snapshot;
	InvalidSnapshot.AdjustedPoints.Reset();
	const int32 OriginalLaneCount = InvalidSnapshot.LaneProfiles[2].Lanes.Num();
	TestFalse(TEXT("An incomplete entry is rejected"), InvalidSnapshot.SetLaneProfileForEntry(2, NewProfile));
	TestEqual(TEXT("Rejected profile leaves the snapshot unchanged"), InvalidSnapshot.LaneProfiles[2].Lanes.Num(), OriginalLaneCount);

	FZoneShapeSnapshot Spline;
	Spline.ShapeType = FZoneShapeType::Spline;
	Spline.LaneProfiles.Add(Snapshot.LaneProfiles[0]);
	Spline.Points.AddDefaulted(2);
	Spline.Points[0].TangentLength = 123.0f;
	Spline.AdjustedPoints = Spline.Points;
	TestTrue(TEXT("A spline accepts its common profile"), Spline.SetLaneProfileForEntry(0, NewProfile));
	TestEqual(TEXT("Spline control tangent is not overwritten"), Spline.Points[0].TangentLength, 123.0f);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRoadNetworkProfileAutoTangentTest,
	"ZoneGraph.RoadNetworkRebuilder.ProfileEditMatchesShapeAutoTangents",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRoadNetworkProfileAutoTangentTest::RunTest(const FString& Parameters)
{
	FZoneLaneProfile OriginalProfile;
	OriginalProfile.Name = TEXT("ProfileAutoTangentOriginal");
	FZoneLaneDesc IncomingLane;
	IncomingLane.Width = 350.0f;
	OriginalProfile.Lanes.Add(IncomingLane);
	FZoneLaneDesc OutgoingLane = IncomingLane;
	OutgoingLane.Direction = EZoneLaneDirection::Backward;
	OriginalProfile.Lanes.Add(OutgoingLane);
	FZoneLaneProfile WideProfile = OriginalProfile;
	WideProfile.ID = FGuid::NewGuid();
	WideProfile.Name = TEXT("ProfileAutoTangentWide");
	WideProfile.Lanes[0].Width = 850.0f;

	TArray<FZoneLaneProfile>& Profiles = const_cast<TArray<FZoneLaneProfile>&>(GetMutableDefault<UZoneGraphSettings>()->GetLaneProfiles());
	Profiles.Add(OriginalProfile);
	Profiles.Add(WideProfile);
	ON_SCOPE_EXIT
	{
		Profiles.RemoveAll([&OriginalProfile, &WideProfile](const FZoneLaneProfile& Profile)
		{
			return Profile.ID == OriginalProfile.ID || Profile.ID == WideProfile.ID;
		});
	};

	UZoneShapeComponent* Shape = NewObject<UZoneShapeComponent>();
	Shape->SetShapeType(FZoneShapeType::Polygon);
	Shape->SetCommonLaneProfile(FZoneLaneProfileRef(OriginalProfile));
	TArray<FZoneShapePoint>& ShapePoints = Shape->GetMutablePoints();
	ShapePoints.Reset();
	ShapePoints.Emplace(FVector(1500.0, 0.0, 0.0));
	ShapePoints.Emplace(FVector(500.0, 1000.0, 0.0));
	ShapePoints.Emplace(FVector(-500.0, 1000.0, 0.0));
	ShapePoints.Emplace(FVector(-1500.0, 0.0, 0.0));
	ShapePoints.Emplace(FVector(-500.0, -1000.0, 0.0));
	ShapePoints.Emplace(FVector(500.0, -1000.0, 0.0));
	ShapePoints[0].Type = FZoneShapePointType::LaneProfile;
	ShapePoints[0].SetRotationFromForwardAndUp(FVector::BackwardVector, FVector::UpVector);
	ShapePoints[1].Type = FZoneShapePointType::AutoBezier;
	ShapePoints[1].Rotation.Roll = 17.0f;
	ShapePoints[2].Type = FZoneShapePointType::Sharp;
	ShapePoints[2].Rotation.Roll = 9.0f;
	ShapePoints[3].Type = FZoneShapePointType::LaneProfile;
	ShapePoints[3].SetRotationFromForwardAndUp(FVector::ForwardVector, FVector::UpVector);
	ShapePoints[4].Type = FZoneShapePointType::AutoBezier;
	ShapePoints[5].Type = FZoneShapePointType::Sharp;
	Shape->SlotTypes.SetNum(ShapePoints.Num());
	Shape->UpdateShape();

	FZoneShapeSnapshot Snapshot;
	Snapshot.ShapeType = FZoneShapeType::Polygon;
	Snapshot.ZoneIndex = 0;
	Snapshot.Points.Append(Shape->GetPoints());
	Snapshot.AdjustedPoints = Snapshot.Points;
	Snapshot.AdjustedPoints[0].Position += FVector(10.0, 20.0, 0.0);
	Snapshot.AdjustedPoints[0].Rotation.Yaw += 7.0f;
	Snapshot.SlotTypes = Shape->SlotTypes;
	for (int32 Index = 0; Index < Snapshot.Points.Num(); ++Index)
	{
		Snapshot.LaneProfiles.Add(OriginalProfile);
	}
	const FZoneShapePoint OriginalAutoPoint = Snapshot.Points[1];
	const FVector SnappedPosition = Snapshot.AdjustedPoints[0].Position;
	const FRotator SnappedRotation = Snapshot.AdjustedPoints[0].Rotation;
	FZoneShapeSnapshot Unchanged = Snapshot;
	TestTrue(TEXT("The original profile can be selected again"), Unchanged.SetLaneProfileForEntry(0, OriginalProfile));
	TestTrue(TEXT("Selecting the current profile does not alter correct geometry"),
		FZoneShapeSnapshot::StaticStruct()->CompareScriptStruct(&Unchanged, &Snapshot, 0));
	FZoneLaneProfile EqualWidthProfile = OriginalProfile;
	EqualWidthProfile.ID = FGuid::NewGuid();
	EqualWidthProfile.Lanes[0].Width -= 100.0f;
	EqualWidthProfile.Lanes[1].Width += 100.0f;
	FZoneShapeSnapshot EqualWidthDraft = Snapshot;
	TestTrue(TEXT("A different profile with the same total width can be staged"), EqualWidthDraft.SetLaneProfileForEntry(0, EqualWidthProfile));
	for (int32 Index = 0; Index < Snapshot.Points.Num(); ++Index)
	{
		TestTrue(FString::Printf(TEXT("Equal-width profile preserves authored point %d"), Index),
			FZoneShapePoint::StaticStruct()->CompareScriptStruct(&Snapshot.Points[Index], &EqualWidthDraft.Points[Index], 0));
		TestTrue(FString::Printf(TEXT("Equal-width profile preserves adjusted point %d"), Index),
			FZoneShapePoint::StaticStruct()->CompareScriptStruct(&Snapshot.AdjustedPoints[Index], &EqualWidthDraft.AdjustedPoints[Index], 0));
	}
	FZoneShapeSnapshot ReversedDraft = Snapshot;
	ReversedDraft.Points[0].bReverseLaneProfile = true;
	ReversedDraft.AdjustedPoints[0].bReverseLaneProfile = true;
	TestTrue(TEXT("A reversed entry accepts the wider profile"), ReversedDraft.SetLaneProfileForEntry(0, WideProfile));
	FZoneLaneProfile ExpectedReversed = WideProfile;
	ExpectedReversed.ReverseLanes();
	TestTrue(TEXT("The reversed entry retains its effective lane order"), ReversedDraft.GetEffectiveLaneProfile(0).Lanes == ExpectedReversed.Lanes);
	TestEqual(TEXT("Reversing does not change the profile width"), ReversedDraft.AdjustedPoints[0].TangentLength, WideProfile.GetLanesTotalWidth() * 0.5f);

	TestTrue(TEXT("The wider profile is staged"), Snapshot.SetLaneProfileForEntry(0, WideProfile));
	ShapePoints[0].LaneProfile = Shape->AddUniquePerPointLaneProfile(FZoneLaneProfileRef(WideProfile));
	Shape->UpdateShape();
	TestTrue(TEXT("The test changes an adjacent automatic tangent"),
		!OriginalAutoPoint.Rotation.Equals(ShapePoints[1].Rotation, KINDA_SMALL_NUMBER)
		|| !FMath::IsNearlyEqual(OriginalAutoPoint.TangentLength, ShapePoints[1].TangentLength));
	for (int32 Index = 0; Index < ShapePoints.Num(); ++Index)
	{
		TestTrue(FString::Printf(TEXT("Authored point %d matches the editor tangent"), Index),
			Snapshot.Points[Index].Rotation.Equals(ShapePoints[Index].Rotation, KINDA_SMALL_NUMBER)
			&& FMath::IsNearlyEqual(Snapshot.Points[Index].TangentLength, ShapePoints[Index].TangentLength));
		if (Index != 0)
		{
			TestTrue(FString::Printf(TEXT("Adjusted point %d retains the editor tangent"), Index),
				Snapshot.AdjustedPoints[Index].Rotation.Equals(ShapePoints[Index].Rotation, KINDA_SMALL_NUMBER)
				&& FMath::IsNearlyEqual(Snapshot.AdjustedPoints[Index].TangentLength, ShapePoints[Index].TangentLength));
		}
	}
	TestTrue(TEXT("The adjusted connector position is preserved"), Snapshot.AdjustedPoints[0].Position.Equals(SnappedPosition));
	TestTrue(TEXT("The adjusted connector orientation is preserved"), Snapshot.AdjustedPoints[0].Rotation.Equals(SnappedRotation));
	TestEqual(TEXT("The adjusted connector gets the new half-width"), Snapshot.AdjustedPoints[0].TangentLength, WideProfile.GetLanesTotalWidth() * 0.5f);

	FZoneShapeSnapshot Unsnapped = Snapshot;
	Unsnapped.AdjustedPoints = Unsnapped.Points;
	FZoneGraphStorage RuntimeStorage;
	FRoadNetworkRebuilder::Rebuild(TArray<FZoneShapeSnapshot>{ Unsnapped }, RuntimeStorage);
	FZoneGraphStorage EditorStorage;
	TArray<FZoneShapeLaneInternalLink> Links;
	ZoneGraphRoadNetworkRebuilderTest::FBuilderTestAccess::AppendShapeToZoneStorage(*Shape, FMatrix::Identity, EditorStorage, Links, nullptr);
	if (TestEqual(TEXT("Runtime and editor produce the same number of boundary points"), RuntimeStorage.BoundaryPoints.Num(), EditorStorage.BoundaryPoints.Num()))
	{
		for (int32 Index = 0; Index < EditorStorage.BoundaryPoints.Num(); ++Index)
		{
			TestTrue(FString::Printf(TEXT("Runtime boundary point %d matches the editor"), Index),
				RuntimeStorage.BoundaryPoints[Index].Equals(EditorStorage.BoundaryPoints[Index], KINDA_SMALL_NUMBER));
		}
	}
	TestTrue(TEXT("The original profile can be restored"), Snapshot.SetLaneProfileForEntry(0, OriginalProfile));
	ShapePoints[0].LaneProfile = FZoneShapePoint::InheritLaneProfile;
	Shape->UpdateShape();
	for (int32 Index = 0; Index < ShapePoints.Num(); ++Index)
	{
		TestTrue(FString::Printf(TEXT("Restored point %d matches the editor tangent"), Index),
			Snapshot.Points[Index].Rotation.Equals(ShapePoints[Index].Rotation, KINDA_SMALL_NUMBER)
			&& FMath::IsNearlyEqual(Snapshot.Points[Index].TangentLength, ShapePoints[Index].TangentLength));
	}
	TestTrue(TEXT("Restoring the profile preserves the adjusted connector position"), Snapshot.AdjustedPoints[0].Position.Equals(SnappedPosition));
	TestTrue(TEXT("Restoring the profile preserves the adjusted connector orientation"), Snapshot.AdjustedPoints[0].Rotation.Equals(SnappedRotation));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRoadNetworkSnapshotSlotEditTest,
	"ZoneGraph.RoadNetworkRebuilder.SlotEditRejectsInvalidIndices",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRoadNetworkSnapshotSlotEditTest::RunTest(const FString& Parameters)
{
	FZoneShapeSnapshot Snapshot = ZoneGraphRoadNetworkRebuilderTest::MakeRingIntersection(4, 1000.0f, FZoneLaneSlotType::Straight);
	const FZoneLaneDesc ExtraLane = Snapshot.LaneProfiles[0].Lanes[0];
	Snapshot.LaneProfiles[0].Lanes.Add(ExtraLane);
	Snapshot.SlotTypes[0].LaneSlots.Reset();

	TestFalse(TEXT("Negative slot is rejected"), Snapshot.SetSlotTypeForEntry(0, -1, FZoneLaneSlotType::LeftTurn));
	TestFalse(TEXT("Slot outside the physical profile is rejected"), Snapshot.SetSlotTypeForEntry(0, 2, FZoneLaneSlotType::LeftTurn));
	TestFalse(TEXT("Extremely large slot is rejected"), Snapshot.SetSlotTypeForEntry(0, MAX_int32, FZoneLaneSlotType::LeftTurn));
	TestFalse(TEXT("Invalid entry is rejected"), Snapshot.SetSlotTypeForEntry(-1, 0, FZoneLaneSlotType::LeftTurn));
	TestFalse(TEXT("Invalid enum is rejected"), Snapshot.SetSlotTypeForEntry(0, 0, static_cast<FZoneLaneSlotType>(255)));
	TestFalse(TEXT("The internal mask marker is not a preset"), Snapshot.SetSlotTypeForEntry(0, 0, FZoneLaneSlotType::UseTurnMask));
	TestFalse(TEXT("Unknown mask bits are rejected"), Snapshot.SetSlotTurnMaskForEntry(0, 0, 16));
	TestFalse(TEXT("Negative masks are rejected"), Snapshot.SetSlotTurnMaskForEntry(0, 0, -1));
	TestEqual(TEXT("Rejected edits do not add slots"), Snapshot.SlotTypes[0].LaneSlots.Num(), 0);

	TestTrue(TEXT("A physical slot can fill missing constraints"), Snapshot.SetSlotTypeForEntry(0, 1, FZoneLaneSlotType::LeftTurn));
	TestEqual(TEXT("Missing constraints are filled only through the requested physical slot"), Snapshot.SlotTypes[0].LaneSlots.Num(), 2);
	TestFalse(TEXT("The intermediate missing slot remains unconfigured"), Snapshot.SlotTypes[0].LaneSlots[0].bIsConfigured);
	TestTrue(TEXT("The requested slot is configured"), Snapshot.SlotTypes[0].LaneSlots[1].bIsConfigured);
	TestTrue(TEXT("The requested slot has the new type"), Snapshot.SlotTypes[0].LaneSlots[1].Type == FZoneLaneSlotType::LeftTurn);

	Snapshot.Points[0].bReverseLaneProfile = true;
	TestFalse(TEXT("A reversed profile uses its effective incoming count"), Snapshot.SetSlotTypeForEntry(0, 1, FZoneLaneSlotType::RightTurn));
	TestTrue(TEXT("A rejected edit preserves the existing type"), Snapshot.SlotTypes[0].LaneSlots[1].Type == FZoneLaneSlotType::LeftTurn);
	TestTrue(TEXT("A physical slot accepts an arbitrary mask"), Snapshot.SetSlotTurnMaskForEntry(0, 0, 9));
	TestTrue(TEXT("Editing an unconfigured slot marks it configured"), Snapshot.SlotTypes[0].LaneSlots[0].bIsConfigured);
	TestEqual(TEXT("The mask is stored on the authored slot"), Snapshot.SlotTypes[0].LaneSlots[0].AllowedTurns, 9);
	TestTrue(TEXT("The combination has the mask marker"), Snapshot.SlotTypes[0].LaneSlots[0].GetPresetType() == FZoneLaneSlotType::UseTurnMask);
	TestFalse(TEXT("An invalid edit is rejected without changing the mask"), Snapshot.SetSlotTurnMaskForEntry(0, 0, 32));
	TestEqual(TEXT("The previous mask remains intact"), Snapshot.SlotTypes[0].LaneSlots[0].AllowedTurns, 9);
	Snapshot.SlotTypes[0].LaneSlots[0].bIsConfigured = false;
	TestTrue(TEXT("A missing slot accepts a custom destination preset"), Snapshot.SetSlotTypeForEntry(0, 0, FZoneLaneSlotType::Custom));
	TestTrue(TEXT("A custom destination also marks the slot configured"), Snapshot.SlotTypes[0].LaneSlots[0].bIsConfigured);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRoadNetworkSparseSlotsCompatibilityTest,
	"ZoneGraph.RoadNetworkRebuilder.SparseSlotsPreserveLegacyRouting",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRoadNetworkSparseSlotsCompatibilityTest::RunTest(const FString& Parameters)
{
	FZoneShapeSnapshot Snapshot = ZoneGraphRoadNetworkRebuilderTest::MakeRingIntersection(4, 10000.0f, FZoneLaneSlotType::StrLeftRightRound);
	Snapshot.ZoneIndex = 0;
	for (int32 PointIndex = 0; PointIndex < Snapshot.Points.Num(); ++PointIndex)
	{
		FZoneLaneProfile& Profile = Snapshot.LaneProfiles[PointIndex];
		const FZoneLaneDesc IncomingLane = Profile.Lanes[0];
		const FZoneLaneDesc OutgoingLane = Profile.Lanes[1];
		Profile.Lanes = { IncomingLane, IncomingLane, IncomingLane, OutgoingLane, OutgoingLane };
		Snapshot.Points[PointIndex].TangentLength = Profile.GetLanesTotalWidth() * 0.5f;
	}
	Snapshot.AdjustedPoints = Snapshot.Points;
	TArray<FSlotInfor>& ExtraSlots = Snapshot.SlotTypes[1].LaneSlots;
	ExtraSlots.SetNum(4);
	ExtraSlots[1].bIsConfigured = false;
	ExtraSlots[2].bIsConfigured = false;
	ExtraSlots[3].AllowedTurns = 32;
	Snapshot.SlotTypes.AddDefaulted_GetRef().LaneSlots.AddDefaulted_GetRef().AllowedTurns = 32;

	FZoneGraphStorage LegacyStorage;
	FRoadNetworkRebuilder::Rebuild(TArray<FZoneShapeSnapshot>{ Snapshot }, LegacyStorage);
	FZoneGraphStorage ValidatedStorage;
	FString Error;
	if (!TestTrue(FString::Printf(TEXT("Sparse and extra slots validate: %s"), *Error),
		FRoadNetworkRebuilder::TryRebuild(TArray<FZoneShapeSnapshot>{ Snapshot }, ValidatedStorage, Error)))
	{
		AddError(Error);
		return false;
	}
	TestTrue(TEXT("Validated rebuild matches every reflected legacy storage field"),
		FZoneGraphStorage::StaticStruct()->CompareScriptStruct(&LegacyStorage, &ValidatedStorage, 0));

	FZoneShapeSnapshot Materialized = Snapshot;
	TestTrue(TEXT("The last physical slot can be materialized"), Materialized.SetSlotTurnMaskForEntry(0, 2, 0));
	TestFalse(TEXT("The intermediate physical slot remains unconfigured"), Materialized.SlotTypes[0].LaneSlots[1].bIsConfigured);
	Materialized.SlotTypes[0].LaneSlots[2].bIsConfigured = false;
	FZoneGraphStorage MaterializedStorage;
	TestTrue(TEXT("Explicit unconfigured slots validate"), FRoadNetworkRebuilder::TryRebuild(TArray<FZoneShapeSnapshot>{ Materialized }, MaterializedStorage, Error));
	TestTrue(TEXT("Unconfigured placeholders reproduce the complete legacy graph"),
		FZoneGraphStorage::StaticStruct()->CompareScriptStruct(&LegacyStorage, &MaterializedStorage, 0));

	FZoneShapeSnapshot Edited = Snapshot;
	TestTrue(TEXT("The last physical slot can be edited"), Edited.SetSlotTurnMaskForEntry(0, 2, 0));
	FZoneGraphStorage EditedStorage;
	TestTrue(TEXT("Editing a sparse high slot validates"), FRoadNetworkRebuilder::TryRebuild(TArray<FZoneShapeSnapshot>{ Edited }, EditedStorage, Error));
	FZoneShapeSnapshot IgnoredValues = Edited;
	FSlotInfor& Gap = IgnoredValues.SlotTypes[0].LaneSlots[1];
	Gap.AllowedTurns = 32;
	Gap.Type = FZoneLaneSlotType::Custom;
	Gap.bUseCustomDestination = false;
	Gap.TangentScale = 4.0f;
	Gap.TurnThresholdAngle = 90.0f;
	Gap.EntryID = 2;
	Gap.SlotIndex = 1;
	FZoneGraphStorage IgnoredStorage;
	TestTrue(TEXT("Unused values in an unconfigured slot validate"), FRoadNetworkRebuilder::TryRebuild(TArray<FZoneShapeSnapshot>{ IgnoredValues }, IgnoredStorage, Error));
	TestTrue(TEXT("An unconfigured gap cannot change links, classifications, or geometry"),
		FZoneGraphStorage::StaticStruct()->CompareScriptStruct(&EditedStorage, &IgnoredStorage, 0));
	FZoneShapeSnapshot IgnoredCustom = IgnoredValues;
	IgnoredCustom.SlotTypes[0].LaneSlots[1].bUseCustomDestination = true;
	FZoneGraphStorage IgnoredCustomStorage;
	TestTrue(TEXT("An unconfigured custom destination also validates"), FRoadNetworkRebuilder::TryRebuild(TArray<FZoneShapeSnapshot>{ IgnoredCustom }, IgnoredCustomStorage, Error));
	TestTrue(TEXT("An unconfigured custom destination cannot change the graph"),
		FZoneGraphStorage::StaticStruct()->CompareScriptStruct(&EditedStorage, &IgnoredCustomStorage, 0));
	FZoneShapeSnapshot ExplicitAllTurns = Edited;
	TestTrue(TEXT("The intermediate slot can be explicitly configured"), ExplicitAllTurns.SetSlotTurnMaskForEntry(0, 1, FSlotInfor::AllTurnMask));
	FZoneGraphStorage ExplicitStorage;
	FRoadNetworkRebuilder::Rebuild(TArray<FZoneShapeSnapshot>{ ExplicitAllTurns }, ExplicitStorage);
	TestFalse(TEXT("All-turn filtering is not equivalent to legacy unconfigured routing"),
		FZoneGraphStorage::StaticStruct()->CompareScriptStruct(&EditedStorage, &ExplicitStorage, 0));

	FZoneShapeSnapshot Defaults;
	TArray<uint8> Bytes;
	FMemoryWriter MemoryWriter(Bytes, true);
	FObjectAndNameAsStringProxyArchive Writer(MemoryWriter, false);
	FZoneShapeSnapshot::StaticStruct()->SerializeItem(Writer, &IgnoredValues, &Defaults);
	FZoneShapeSnapshot Reloaded;
	FMemoryReader MemoryReader(Bytes, true);
	FObjectAndNameAsStringProxyArchive Reader(MemoryReader, true);
	Reader.SetCustomVersions(Writer.GetCustomVersions());
	FZoneShapeSnapshot::StaticStruct()->SerializeItem(Reader, &Reloaded, &Defaults);
	TestFalse(TEXT("An unconfigured gap survives serialization"), Reloaded.SlotTypes[0].LaneSlots[1].bIsConfigured);
	TestTrue(TEXT("The explicitly edited slot survives serialization"), Reloaded.SlotTypes[0].LaneSlots[2].bIsConfigured);
	FZoneGraphStorage ReloadedStorage;
	TestTrue(TEXT("The reloaded sparse graph validates"), FRoadNetworkRebuilder::TryRebuild(TArray<FZoneShapeSnapshot>{ Reloaded }, ReloadedStorage, Error));
	TestTrue(TEXT("The serialized graph retains its complete routing"),
		FZoneGraphStorage::StaticStruct()->CompareScriptStruct(&EditedStorage, &ReloadedStorage, 0));

	FZoneShapeSnapshot SparseEntries = Snapshot;
	SparseEntries.SlotTypes.SetNum(2);
	FZoneGraphStorage SparseEntryLegacy;
	FRoadNetworkRebuilder::Rebuild(TArray<FZoneShapeSnapshot>{ SparseEntries }, SparseEntryLegacy);
	FZoneGraphStorage SparseEntryValidated;
	TestTrue(TEXT("Missing per-entry arrays preserve legacy behavior"), FRoadNetworkRebuilder::TryRebuild(TArray<FZoneShapeSnapshot>{ SparseEntries }, SparseEntryValidated, Error));
	TestTrue(TEXT("Missing entry arrays produce the same complete graph"),
		FZoneGraphStorage::StaticStruct()->CompareScriptStruct(&SparseEntryLegacy, &SparseEntryValidated, 0));
	TestTrue(TEXT("A profile can be changed when its entry array is absent"), SparseEntries.SetLaneProfileForEntry(3, SparseEntries.LaneProfiles[3]));
	TestTrue(TEXT("A missing entry and its final slot can be edited"), SparseEntries.SetSlotTurnMaskForEntry(3, 2, 1));
	TestTrue(TEXT("A newly created intermediate entry remains empty"), SparseEntries.SlotTypes[2].LaneSlots.IsEmpty());
	TestFalse(TEXT("The first newly created slot remains unconfigured"), SparseEntries.SlotTypes[3].LaneSlots[0].bIsConfigured);
	TestFalse(TEXT("The second newly created slot remains unconfigured"), SparseEntries.SlotTypes[3].LaneSlots[1].bIsConfigured);
	TestTrue(TEXT("Only the requested new slot is configured"), SparseEntries.SlotTypes[3].LaneSlots[2].bIsConfigured);

	FZoneShapeSnapshot Expanded = Snapshot;
	FZoneLaneProfile ExpandedProfile = Expanded.LaneProfiles[1];
	const FZoneLaneDesc AdditionalLane = ExpandedProfile.Lanes[0];
	ExpandedProfile.Lanes.Add(AdditionalLane);
	TestTrue(TEXT("The profile can expose a previously inactive slot"), Expanded.SetLaneProfileForEntry(1, ExpandedProfile));
	FZoneGraphStorage PreservedStorage = ValidatedStorage;
	TestFalse(TEXT("An invalid extra mask is rejected once its lane becomes active"), FRoadNetworkRebuilder::TryRebuild(TArray<FZoneShapeSnapshot>{ Expanded }, PreservedStorage, Error));
	TestTrue(TEXT("Rejected activation preserves the previous graph"),
		FZoneGraphStorage::StaticStruct()->CompareScriptStruct(&ValidatedStorage, &PreservedStorage, 0));

	IConsoleVariable* ConnectEvenly = IConsoleManager::Get().FindConsoleVariable(TEXT("ai.debug.zonegraph.generation.ConnectEvently"));
	if (!TestNotNull(TEXT("The generation balancing option exists"), ConnectEvenly))
	{
		return false;
	}
	const int32 PreviousConnectEvenly = ConnectEvenly->GetInt();
	ON_SCOPE_EXIT { ConnectEvenly->Set(PreviousConnectEvenly, ECVF_SetByCode); };
	ConnectEvenly->Set(0, ECVF_SetByCode);
	FZoneGraphStorage BeforeIndependentEdit;
	FZoneGraphStorage AfterIndependentEdit;
	FRoadNetworkRebuilder::Rebuild(TArray<FZoneShapeSnapshot>{ Snapshot }, BeforeIndependentEdit);
	FRoadNetworkRebuilder::Rebuild(TArray<FZoneShapeSnapshot>{ Edited }, AfterIndependentEdit);
	TArray<const FZoneLaneData*> BeforeGapLanes;
	TArray<const FZoneLaneData*> AfterGapLanes;
	for (const FZoneLaneData& Lane : BeforeIndependentEdit.Lanes)
	{
		if (Lane.StartEntryId == 0 && Lane.SourceSlotIndex == 1) BeforeGapLanes.Add(&Lane);
	}
	for (const FZoneLaneData& Lane : AfterIndependentEdit.Lanes)
	{
		if (Lane.StartEntryId == 0 && Lane.SourceSlotIndex == 1) AfterGapLanes.Add(&Lane);
	}
	TestTrue(TEXT("The unconfigured lane has connections"), !BeforeGapLanes.IsEmpty());
	if (TestEqual(TEXT("Independent edits preserve the unconfigured lane connection count"), BeforeGapLanes.Num(), AfterGapLanes.Num()))
	{
		for (int32 LaneIndex = 0; LaneIndex < BeforeGapLanes.Num(); ++LaneIndex)
		{
			const FZoneLaneData& Before = *BeforeGapLanes[LaneIndex];
			const FZoneLaneData& After = *AfterGapLanes[LaneIndex];
			TestEqual(TEXT("The destination entry is unchanged"), Before.EndEntryId, After.EndEntryId);
			TestTrue(TEXT("The legacy turn classification is unchanged"), Before.TurnType == After.TurnType);
			TestTrue(TEXT("The lane tags are unchanged"), Before.Tags == After.Tags);
			if (TestEqual(TEXT("The lane point count is unchanged"), Before.GetNumPoints(), After.GetNumPoints()))
			{
				for (int32 PointIndex = 0; PointIndex < Before.GetNumPoints(); ++PointIndex)
				{
					TestTrue(TEXT("Lane geometry is unchanged"), BeforeIndependentEdit.LanePoints[Before.PointsBegin + PointIndex].Equals(AfterIndependentEdit.LanePoints[After.PointsBegin + PointIndex]));
				}
			}
		}
	}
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

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRoadNetworkRightTurnPerExitTest,
	"ZoneGraph.RoadNetworkRebuilder.RightTurnUsesLocalDestinationSlot",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRoadNetworkRightTurnPerExitTest::RunTest(const FString& Parameters)
{
	FZoneShapeSnapshot Snapshot = ZoneGraphRoadNetworkRebuilderTest::MakeRingIntersection(5, 10000.0f, FZoneLaneSlotType::RightTurn);
	for (int32 PointIndex = 0; PointIndex < Snapshot.Points.Num(); ++PointIndex)
	{
		const FZoneLaneDesc ExtraLane = Snapshot.LaneProfiles[PointIndex].Lanes[1];
		Snapshot.LaneProfiles[PointIndex].Lanes.Add(ExtraLane);
		Snapshot.Points[PointIndex].TangentLength = Snapshot.LaneProfiles[PointIndex].GetLanesTotalWidth() * 0.5f;
		Snapshot.SlotTypes[PointIndex].LaneSlots[0].TurnThresholdAngle = 10.0f;
	}

	TArray<FZoneShapeSnapshot> Snapshots;
	Snapshots.Add(Snapshot);
	FZoneGraphStorage Storage;
	FRoadNetworkRebuilder::Rebuild(Snapshots, Storage);

	int32 RightExitThreeCount = 0;
	int32 RightExitFourCount = 0;
	for (const FZoneLaneData& Lane : Storage.Lanes)
	{
		if (Lane.StartEntryId == 0 && Lane.TurnType == FZoneLaneSlotType::RightTurn)
		{
			RightExitThreeCount += Lane.EndEntryId == 3 ? 1 : 0;
			RightExitFourCount += Lane.EndEntryId == 4 ? 1 : 0;
		}
	}
	TestEqual(TEXT("The first right-side exit keeps one destination slot"), RightExitFourCount, 1);
	TestEqual(TEXT("The second right-side exit keeps one destination slot"), RightExitThreeCount, 1);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRoadNetworkTurnPresetsTest,
	"ZoneGraph.RoadNetworkRebuilder.StraightLeftRightAndRoundPresets",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRoadNetworkTurnPresetsTest::RunTest(const FString& Parameters)
{
	FZoneShapeSnapshot Snapshot = ZoneGraphRoadNetworkRebuilderTest::MakeRingIntersection(4, 10000.0f, FZoneLaneSlotType::StrLeftRight);
	for (int32 PointIndex = 0; PointIndex < Snapshot.Points.Num(); ++PointIndex)
	{
		Snapshot.Points[PointIndex].TangentLength = Snapshot.LaneProfiles[PointIndex].GetLanesTotalWidth() * 0.5f;
	}

	auto CheckPreset = [this, &Snapshot](const FZoneLaneSlotType Preset, const bool bExpectUTurn)
	{
		Snapshot.SlotTypes[0].LaneSlots[0].SetPresetType(Preset);
		FZoneGraphStorage Storage;
		FRoadNetworkRebuilder::Rebuild(TArray<FZoneShapeSnapshot>{ Snapshot }, Storage);
		TSet<FZoneLaneSlotType> TurnTypes;
		bool bHasUTurn = false;
		for (const FZoneLaneData& Lane : Storage.Lanes)
		{
			if (Lane.StartEntryId == 0)
			{
				TurnTypes.Add(Lane.TurnType);
				bHasUTurn |= Lane.EndEntryId == Lane.StartEntryId;
			}
		}
		TestTrue(TEXT("Straight remains allowed"), TurnTypes.Contains(FZoneLaneSlotType::Straight));
		TestTrue(TEXT("Left remains allowed"), TurnTypes.Contains(FZoneLaneSlotType::LeftTurn));
		TestTrue(TEXT("Right remains allowed"), TurnTypes.Contains(FZoneLaneSlotType::RightTurn));
		TestEqual(TEXT("Only the Round preset allows a U-turn"), bHasUTurn, bExpectUTurn);
		TestEqual(TEXT("The U-turn result is classified separately"), TurnTypes.Contains(FZoneLaneSlotType::TurnAround), bExpectUTurn);
	};
	CheckPreset(FZoneLaneSlotType::StrLeftRight, false);
	CheckPreset(FZoneLaneSlotType::StrLeftRightRound, true);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRoadNetworkTurnMaskCombinationsTest,
	"ZoneGraph.RoadNetworkRebuilder.AllTurnMaskCombinations",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRoadNetworkTurnMaskCombinationsTest::RunTest(const FString& Parameters)
{
	FZoneShapeSnapshot Snapshot = ZoneGraphRoadNetworkRebuilderTest::MakeRingIntersection(4, 10000.0f, FZoneLaneSlotType::StrLeftRightRound);
	for (int32 PointIndex = 0; PointIndex < Snapshot.Points.Num(); ++PointIndex)
	{
		Snapshot.Points[PointIndex].TangentLength = Snapshot.LaneProfiles[PointIndex].GetLanesTotalWidth() * 0.5f;
	}

	for (int32 TurnMask = 0; TurnMask <= FSlotInfor::AllTurnMask; ++TurnMask)
	{
		TestTrue(TEXT("A four-bit mask is accepted"), Snapshot.SetSlotTurnMaskForEntry(0, 0, TurnMask));
		FZoneGraphStorage Storage;
		FRoadNetworkRebuilder::Rebuild(TArray<FZoneShapeSnapshot>{ Snapshot }, Storage);
		int32 ObservedMask = 0;
		for (const FZoneLaneData& Lane : Storage.Lanes)
		{
			if (Lane.StartEntryId != 0)
			{
				continue;
			}
			int32 TurnFlag = 0;
			switch (Lane.TurnType)
			{
			case FZoneLaneSlotType::Straight: TurnFlag = static_cast<int32>(EZoneLaneTurnFlags::Straight); break;
			case FZoneLaneSlotType::LeftTurn: TurnFlag = static_cast<int32>(EZoneLaneTurnFlags::LeftTurn); break;
			case FZoneLaneSlotType::RightTurn: TurnFlag = static_cast<int32>(EZoneLaneTurnFlags::RightTurn); break;
			case FZoneLaneSlotType::TurnAround: TurnFlag = static_cast<int32>(EZoneLaneTurnFlags::TurnAround); break;
			default: AddError(TEXT("Generated lane has a non-geometric turn type")); break;
			}
			TestEqual(TEXT("Same-entry connections are U-turns"), Lane.StartEntryId == Lane.EndEntryId, Lane.TurnType == FZoneLaneSlotType::TurnAround);
			ObservedMask |= TurnFlag;
		}
		TestEqual(FString::Printf(TEXT("Mask %d produces exactly its enabled movements"), TurnMask), ObservedMask, TurnMask);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRoadNetworkLegacyTurnMaskSerializationTest,
	"ZoneGraph.RoadNetworkRebuilder.TurnMaskSerializationAndLegacyMigration",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRoadNetworkLegacyTurnMaskSerializationTest::RunTest(const FString& Parameters)
{
	FZoneShapeSnapshot Saved = ZoneGraphRoadNetworkRebuilderTest::MakeRingIntersection(4, 10000.0f, FZoneLaneSlotType::Straight);
	for (int32 PointIndex = 0; PointIndex < Saved.Points.Num(); ++PointIndex)
	{
		Saved.Points[PointIndex].TangentLength = Saved.LaneProfiles[PointIndex].GetLanesTotalWidth() * 0.5f;
	}
	Saved.SlotTypes[0].LaneSlots[0].Type = FZoneLaneSlotType::StrLeftRight;
	Saved.SlotTypes[1].LaneSlots[0].Type = FZoneLaneSlotType::LeftTurnAround;
	Saved.SlotTypes[2].LaneSlots[0].Type = FZoneLaneSlotType::Custom;
	Saved.SlotTypes[2].LaneSlots[0].EntryID = 3;
	Saved.SlotTypes[2].LaneSlots[0].SlotIndex = 2;
	FZoneShapeSnapshot Defaults;
	TArray<uint8> LegacyBytes;
	FMemoryWriter LegacyMemoryWriter(LegacyBytes, true);
	FObjectAndNameAsStringProxyArchive LegacyWriter(LegacyMemoryWriter, false);
	FZoneShapeSnapshot::StaticStruct()->SerializeItem(LegacyWriter, &Saved, &Defaults);

	FZoneShapeSnapshot LoadedLegacy;
	FMemoryReader LegacyMemoryReader(LegacyBytes, true);
	FObjectAndNameAsStringProxyArchive LegacyReader(LegacyMemoryReader, true);
	LegacyReader.SetCustomVersions(FCustomVersionContainer());
	FZoneShapeSnapshot::StaticStruct()->SerializeItem(LegacyReader, &LoadedLegacy, &Defaults);
	if (!TestEqual(TEXT("Legacy snapshot has four slot arrays"), LoadedLegacy.SlotTypes.Num(), 4))
	{
		return false;
	}
	const FSlotInfor& LegacyAllTurns = LoadedLegacy.SlotTypes[0].LaneSlots[0];
	TestTrue(TEXT("Legacy serialized slots default to configured"), LegacyAllTurns.bIsConfigured);
	TestEqual(TEXT("Old StrLeftRight retains all four turns"), LegacyAllTurns.AllowedTurns, FSlotInfor::AllTurnMask);
	TestTrue(TEXT("Old StrLeftRight migrates to the Round preset"), LegacyAllTurns.GetPresetType() == FZoneLaneSlotType::StrLeftRightRound);
	TestEqual(TEXT("Old LeftTurnAround migrates to the two flags"), LoadedLegacy.SlotTypes[1].LaneSlots[0].AllowedTurns, 10);
	const FSlotInfor& LegacyCustom = LoadedLegacy.SlotTypes[2].LaneSlots[0];
	TestTrue(TEXT("Old Custom keeps its separate destination mode"), LegacyCustom.bUseCustomDestination);
	TestEqual(TEXT("Old Custom entry is preserved"), LegacyCustom.EntryID, 3);
	TestEqual(TEXT("Old Custom slot is preserved"), LegacyCustom.SlotIndex, 2);
	FZoneGraphStorage LegacyStorage;
	FRoadNetworkRebuilder::Rebuild(TArray<FZoneShapeSnapshot>{ LoadedLegacy }, LegacyStorage);
	TestTrue(TEXT("A migrated legacy entry still generates a U-turn"), LegacyStorage.Lanes.ContainsByPredicate([](const FZoneLaneData& Lane)
	{
		return Lane.StartEntryId == 0 && Lane.EndEntryId == 0 && Lane.TurnType == FZoneLaneSlotType::TurnAround;
	}));

	FZoneShapeSnapshot NewSaved = Saved;
	NewSaved.SlotTypes[0].LaneSlots[0].SetPresetType(FZoneLaneSlotType::StrLeftRight);
	NewSaved.SlotTypes[1].LaneSlots[0].SetAllowedTurns(9);
	NewSaved.SlotTypes[2].LaneSlots[0].SetAllowedTurns(0);
	TArray<uint8> NewBytes;
	FMemoryWriter NewMemoryWriter(NewBytes, true);
	FObjectAndNameAsStringProxyArchive NewWriter(NewMemoryWriter, false);
	FZoneShapeSnapshot::StaticStruct()->SerializeItem(NewWriter, &NewSaved, &Defaults);

	FZoneShapeSnapshot NewLoaded;
	FMemoryReader NewMemoryReader(NewBytes, true);
	FObjectAndNameAsStringProxyArchive NewReader(NewMemoryReader, true);
	NewReader.SetCustomVersions(NewWriter.GetCustomVersions());
	FZoneShapeSnapshot::StaticStruct()->SerializeItem(NewReader, &NewLoaded, &Defaults);
	if (!TestEqual(TEXT("New snapshot has four slot arrays"), NewLoaded.SlotTypes.Num(), 4))
	{
		return false;
	}
	TestEqual(TEXT("New StrLeftRight excludes U-turns after reload"), NewLoaded.SlotTypes[0].LaneSlots[0].AllowedTurns, 7);
	TestEqual(TEXT("Arbitrary masks survive reload"), NewLoaded.SlotTypes[1].LaneSlots[0].AllowedTurns, 9);
	TestEqual(TEXT("An empty mask survives reload"), NewLoaded.SlotTypes[2].LaneSlots[0].AllowedTurns, 0);
	TestFalse(TEXT("Mask editing exits Custom mode"), NewLoaded.SlotTypes[2].LaneSlots[0].bUseCustomDestination);
	FZoneGraphStorage NewStorage;
	FRoadNetworkRebuilder::Rebuild(TArray<FZoneShapeSnapshot>{ NewLoaded }, NewStorage);
	TestFalse(TEXT("The new StrLeftRight preset does not generate a U-turn"), NewStorage.Lanes.ContainsByPredicate([](const FZoneLaneData& Lane)
	{
		return Lane.StartEntryId == 0 && Lane.EndEntryId == 0;
	}));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRoadNetworkTurnMaskRoutingRestrictionsTest,
	"ZoneGraph.RoadNetworkRebuilder.TurnMasksApplyToRoutingRestrictions",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRoadNetworkTurnMaskRoutingRestrictionsTest::RunTest(const FString& Parameters)
{
	const EZoneShapeLaneConnectionRestrictions Restrictions[] = {
		EZoneShapeLaneConnectionRestrictions::OneLanePerDestination,
		EZoneShapeLaneConnectionRestrictions::MergeLanesToOneDestinationLane,
	};
	for (const EZoneShapeLaneConnectionRestrictions Restriction : Restrictions)
	{
		FZoneShapeSnapshot Snapshot = ZoneGraphRoadNetworkRebuilderTest::MakeRingIntersection(4, 10000.0f, FZoneLaneSlotType::StrLeftRightRound);
		for (int32 PointIndex = 0; PointIndex < Snapshot.Points.Num(); ++PointIndex)
		{
			Snapshot.Points[PointIndex].TangentLength = Snapshot.LaneProfiles[PointIndex].GetLanesTotalWidth() * 0.5f;
		}
		Snapshot.Points[0].SetLaneConnectionRestrictions(Restriction);
		for (const int32 TurnMask : { 0, static_cast<int32>(EZoneLaneTurnFlags::LeftTurn) })
		{
			Snapshot.SetSlotTurnMaskForEntry(0, 0, TurnMask);
			FZoneGraphStorage Storage;
			FRoadNetworkRebuilder::Rebuild(TArray<FZoneShapeSnapshot>{ Snapshot }, Storage);
			int32 EntryLaneCount = 0;
			for (const FZoneLaneData& Lane : Storage.Lanes)
			{
				if (Lane.StartEntryId == 0)
				{
					++EntryLaneCount;
					TestTrue(TEXT("Routing restriction preserves the allowed turn"), Lane.TurnType == FZoneLaneSlotType::LeftTurn);
				}
			}
			TestEqual(TEXT("A disabled entry never gets a routing fallback"), EntryLaneCount == 0, TurnMask == 0);
		}
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRoadNetworkTurnMaskFillDestinationTest,
	"ZoneGraph.RoadNetworkRebuilder.FillEmptyDestinationRespectsTurnMaskAndCustom",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRoadNetworkTurnMaskFillDestinationTest::RunTest(const FString& Parameters)
{
	IConsoleVariable* FillEmpty = IConsoleManager::Get().FindConsoleVariable(TEXT("ai.debug.zonegraph.generation.FillEmptyDestination"));
	if (!TestNotNull(TEXT("The generation option exists"), FillEmpty))
	{
		return false;
	}
	const int32 PreviousFillEmpty = FillEmpty->GetInt();
	FillEmpty->Set(1, ECVF_SetByCode);

	FZoneShapeSnapshot Snapshot = ZoneGraphRoadNetworkRebuilderTest::MakeRingIntersection(4, 10000.0f, FZoneLaneSlotType::StrLeftRightRound);
	for (int32 PointIndex = 0; PointIndex < Snapshot.Points.Num(); ++PointIndex)
	{
		const FZoneLaneDesc ExtraLane = Snapshot.LaneProfiles[PointIndex].Lanes[1];
		Snapshot.LaneProfiles[PointIndex].Lanes.Add(ExtraLane);
		Snapshot.Points[PointIndex].TangentLength = Snapshot.LaneProfiles[PointIndex].GetLanesTotalWidth() * 0.5f;
	}
	Snapshot.SetSlotTypeForEntry(0, 0, FZoneLaneSlotType::RightTurn);
	FZoneGraphStorage RightStorage;
	FRoadNetworkRebuilder::Rebuild(TArray<FZoneShapeSnapshot>{ Snapshot }, RightStorage);
	int32 RightCount = 0;
	for (const FZoneLaneData& Lane : RightStorage.Lanes)
	{
		if (Lane.StartEntryId == 0)
		{
			++RightCount;
			TestTrue(TEXT("Filling cannot add a disallowed or misclassified turn"), Lane.TurnType == FZoneLaneSlotType::RightTurn);
		}
	}
	TestEqual(TEXT("Only the permitted destination slot is used for right turns"), RightCount, 1);

	FSlotInfor& CustomSlot = Snapshot.SlotTypes[0].LaneSlots[0];
	CustomSlot.SetPresetType(FZoneLaneSlotType::Custom);
	CustomSlot.EntryID = 1;
	CustomSlot.SlotIndex = 0;
	FZoneGraphStorage CustomStorage;
	FRoadNetworkRebuilder::Rebuild(TArray<FZoneShapeSnapshot>{ Snapshot }, CustomStorage);
	int32 CustomCount = 0;
	for (const FZoneLaneData& Lane : CustomStorage.Lanes)
	{
		if (Lane.StartEntryId == 0)
		{
			++CustomCount;
			TestEqual(TEXT("Custom destination entry is retained"), static_cast<int32>(Lane.EndEntryId), 1);
			TestTrue(TEXT("Custom result remains distinct"), Lane.TurnType == FZoneLaneSlotType::Custom);
		}
	}
	TestEqual(TEXT("Custom does not expand to another destination slot"), CustomCount, 1);
	FillEmpty->Set(PreviousFillEmpty, ECVF_SetByCode);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRoadNetworkTurnMaskValidationAndHashTest,
	"ZoneGraph.RoadNetworkRebuilder.InvalidTurnMaskAndShapeHash",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRoadNetworkTurnMaskValidationAndHashTest::RunTest(const FString& Parameters)
{
	FZoneShapeSnapshot Snapshot = ZoneGraphRoadNetworkRebuilderTest::MakeRingIntersection(4, 10000.0f, FZoneLaneSlotType::Straight);
	Snapshot.ZoneIndex = 0;
	for (int32 PointIndex = 0; PointIndex < Snapshot.Points.Num(); ++PointIndex)
	{
		Snapshot.Points[PointIndex].TangentLength = Snapshot.LaneProfiles[PointIndex].GetLanesTotalWidth() * 0.5f;
	}
	Snapshot.AdjustedPoints = Snapshot.Points;
	Snapshot.SlotTypes[0].LaneSlots[0].AllowedTurns = 16;
	FZoneGraphStorage Storage;
	FString Error;
	TestFalse(TEXT("Publication rejects unknown mask bits"), FRoadNetworkRebuilder::TryRebuild(TArray<FZoneShapeSnapshot>{ Snapshot }, Storage, Error));
	TestTrue(TEXT("The rejection identifies the mask"), Error.Contains(TEXT("turn mask")));

	UZoneShapeComponent* Shape = NewObject<UZoneShapeComponent>();
	Shape->SlotTypes.AddDefaulted();
	Shape->SlotTypes[0].LaneSlots.AddDefaulted();
	const uint32 BeforeHash = Shape->GetShapeHash();
	Shape->SlotTypes[0].LaneSlots[0].AllowedTurns = 9;
	TestNotEqual(TEXT("Editing a turn mask changes the shape hash"), Shape->GetShapeHash(), BeforeHash);
	const uint32 ConfiguredHash = Shape->GetShapeHash();
	Shape->SlotTypes[0].LaneSlots[0].bIsConfigured = false;
	TestNotEqual(TEXT("Changing whether a slot is configured changes the shape hash"), Shape->GetShapeHash(), ConfiguredHash);
	return true;
}

namespace
{
	FZoneLaneProfile MakeTestLaneProfile(const int32 ForwardCount, const int32 BackwardCount, const float WidthCm = 350.0f, const FZoneGraphTagMask Tags = FZoneGraphTagMask(1))
	{
		FZoneLaneProfile Profile;
		for (int32 i = 0; i < ForwardCount; ++i)
		{
			FZoneLaneDesc Lane;
			Lane.Width = WidthCm;
			Lane.Direction = EZoneLaneDirection::Forward;
			Lane.Tags = Tags;
			Profile.Lanes.Add(Lane);
		}
		for (int32 i = 0; i < BackwardCount; ++i)
		{
			FZoneLaneDesc Lane;
			Lane.Width = WidthCm;
			Lane.Direction = EZoneLaneDirection::Backward;
			Lane.Tags = Tags;
			Profile.Lanes.Add(Lane);
		}
		return Profile;
	}

	FZoneShapeSnapshot MakeOrthoIntersectionAt(const FVector& Center, const float Radius, const FZoneLaneProfile& EdgeProfile, const int32 ZoneIndex)
	{
		FZoneShapeSnapshot Snapshot;
		Snapshot.ShapeType = FZoneShapeType::Polygon;
		Snapshot.PolygonRoutingType = EZoneShapePolygonRoutingType::Arcs;
		Snapshot.ZoneIndex = ZoneIndex;

		const FVector Offsets[4] = {
			FVector(Radius, 0.0f, 0.0f),   // 0: East
			FVector(0.0f, Radius, 0.0f),   // 1: South
			FVector(-Radius, 0.0f, 0.0f),  // 2: West
			FVector(0.0f, -Radius, 0.0f)   // 3: North
		};

		const float HalfWidth = EdgeProfile.GetLanesTotalWidth() * 0.5f;
		int32 ForwardCount = 0;
		for (const FZoneLaneDesc& Lane : EdgeProfile.Lanes)
		{
			if (Lane.Direction == EZoneLaneDirection::Forward)
			{
				++ForwardCount;
			}
		}

		for (int32 i = 0; i < 4; ++i)
		{
			FZoneShapePoint Pt(Center + Offsets[i]);
			Pt.Type = FZoneShapePointType::LaneProfile;
			Pt.SetRotationFromForwardAndUp(-Offsets[i].GetSafeNormal(), FVector::UpVector);
			Pt.TangentLength = HalfWidth;
			Snapshot.Points.Add(Pt);
			Snapshot.LaneProfiles.Add(EdgeProfile);

			FZoneLaneSlotTypesArray Slots;
			for (int32 s = 0; s < ForwardCount; ++s)
			{
				FSlotInfor Slot;
				Slot.SetPresetType(FZoneLaneSlotType::StrLeftRight);
				Slot.TangentScale = 1.0f;
				Slot.TurnThresholdAngle = 25.0f;
				Slots.LaneSlots.Add(Slot);
			}
			Snapshot.SlotTypes.Add(MoveTemp(Slots));
		}

		Snapshot.AdjustedPoints = Snapshot.Points;
		return Snapshot;
	}

	TSet<int32> CollectReachableLanes(const FZoneGraphStorage& Storage, const TArray<int32>& StartLanes)
	{
		TSet<int32> Visited;
		TArray<int32> Queue = StartLanes;
		for (const int32 Start : StartLanes)
		{
			Visited.Add(Start);
		}
		for (int32 Head = 0; Head < Queue.Num(); ++Head)
		{
			const int32 Cur = Queue[Head];
			if (!Storage.Lanes.IsValidIndex(Cur))
			{
				continue;
			}
			const FZoneLaneData& Lane = Storage.Lanes[Cur];
			for (int32 LinkIdx = Lane.LinksBegin; LinkIdx < Lane.LinksEnd; ++LinkIdx)
			{
				const FZoneLaneLinkData& Link = Storage.LaneLinks[LinkIdx];
				if (Link.Type == EZoneLaneLinkType::Outgoing && !Visited.Contains(Link.DestLaneIndex))
				{
					Visited.Add(Link.DestLaneIndex);
					Queue.Add(Link.DestLaneIndex);
				}
			}
		}
		return Visited;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRoadChannelizationCompatFilterTest,
	"ZoneGraph.RoadNetworkRebuilder.ChannelizationCompatibilityFilter",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRoadChannelizationCompatFilterTest::RunTest(const FString& Parameters)
{
	const FZoneLaneProfile Fixed2In2Out = MakeTestLaneProfile(2, 2, 350.0f);
	const FZoneLaneProfile Cand3In1Out = MakeTestLaneProfile(3, 1, 350.0f);
	const FZoneLaneProfile Cand1In3Out = MakeTestLaneProfile(1, 3, 350.0f);
	const FZoneLaneProfile Cand4In0Out = MakeTestLaneProfile(4, 0, 350.0f);
	const FZoneLaneProfile Cand0In4Out = MakeTestLaneProfile(0, 4, 350.0f);
	const FZoneLaneProfile Cand3In3Out = MakeTestLaneProfile(3, 3, 350.0f);
	const FZoneLaneProfile CandWrongTag = MakeTestLaneProfile(3, 1, 350.0f, FZoneGraphTagMask(1 << 10));

	FString Reason;
	TestTrue(TEXT("同总宽 2进2出 允许切换为 3进1出"),
		FRoadChannelizationSplitter::IsProfileCompatibleWithFixedRoad(Fixed2In2Out, Cand3In1Out, 1.0f, &Reason));
	TestTrue(TEXT("同总宽 2进2出 允许切换为 1进3出"),
		FRoadChannelizationSplitter::IsProfileCompatibleWithFixedRoad(Fixed2In2Out, Cand1In3Out, 1.0f, &Reason));
	TestTrue(TEXT("同总宽 2进2出 允许保持 2进2出"),
		FRoadChannelizationSplitter::IsProfileCompatibleWithFixedRoad(Fixed2In2Out, Fixed2In2Out, 1.0f, &Reason));

	TestFalse(TEXT("双向红框禁止切换为 4进0出 纯单行道"),
		FRoadChannelizationSplitter::IsProfileCompatibleWithFixedRoad(Fixed2In2Out, Cand4In0Out, 1.0f, &Reason));
	TestTrue(TEXT("拒绝纯单行道返回非空原因"), !Reason.IsEmpty());

	TestFalse(TEXT("双向红框禁止切换为 0进4出 纯单行道"),
		FRoadChannelizationSplitter::IsProfileCompatibleWithFixedRoad(Fixed2In2Out, Cand0In4Out, 1.0f, &Reason));
	TestFalse(TEXT("总宽不一致禁止切换为 3进3出"),
		FRoadChannelizationSplitter::IsProfileCompatibleWithFixedRoad(Fixed2In2Out, Cand3In3Out, 1.0f, &Reason));
	TestFalse(TEXT("Tag 无交集禁止切换"),
		FRoadChannelizationSplitter::IsProfileCompatibleWithFixedRoad(Fixed2In2Out, CandWrongTag, 1.0f, &Reason));

	// 同总宽 22.00m 但不同总车道数（6 车道 3↑+3↓ vs 4 车道 2↑+2↓ 550）必须互斥拒绝
	FZoneLaneProfile Fixed6Lane22m;
	for (int32 i = 0; i < 6; ++i)
	{
		FZoneLaneDesc D;
		D.Width = (i == 0 || i == 5) ? 400.0f : 350.0f;
		D.Direction = (i < 3) ? EZoneLaneDirection::Forward : EZoneLaneDirection::Backward;
		Fixed6Lane22m.Lanes.Add(D);
	}
	const FZoneLaneProfile Cand4Lane550 = MakeTestLaneProfile(2, 2, 550.0f);
	TestFalse(TEXT("同总宽 22m 但总车道数不同的 2↑+2↓ 550 不得混入 6 车道选项"),
		FRoadChannelizationSplitter::IsProfileCompatibleWithFixedRoad(Fixed6Lane22m, Cand4Lane550, 1.0f, &Reason));
	TestTrue(TEXT("车道数不一致返回明确原因"), Reason.Contains(TEXT("lane count")));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRoadChannelizationSingleEndTest,
	"ZoneGraph.RoadNetworkRebuilder.ChannelizationSingleEndSplitAndRebuild",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRoadChannelizationSingleEndTest::RunTest(const FString& Parameters)
{
	const FZoneLaneProfile Profile2In2Out = MakeTestLaneProfile(2, 2, 350.0f);
	const FZoneLaneProfile Profile3In1Out = MakeTestLaneProfile(3, 1, 350.0f);

	for (const bool bSplineEndConnectsIntersection : { true, false })
	{
		TArray<FZoneShapeSnapshot> BaseSnapshots;
		BaseSnapshots.Add(MakeOrthoIntersectionAt(FVector::ZeroVector, 1000.0f, Profile2In2Out, 0));

		FZoneShapeSnapshot Road;
		Road.ShapeType = FZoneShapeType::Spline;
		Road.ZoneIndex = 1;
		Road.LaneProfiles.Add(Profile2In2Out);
		const FVector PtEastEdge(1000.0f, 0.0f, 0.0f);
		const FVector PtFarEnd(5000.0f, 0.0f, 0.0f);
		FZoneShapePoint P0(bSplineEndConnectsIntersection ? PtFarEnd : PtEastEdge);
		FZoneShapePoint P1(bSplineEndConnectsIntersection ? PtEastEdge : PtFarEnd);
		P0.Type = FZoneShapePointType::Sharp;
		P1.Type = FZoneShapePointType::Sharp;
		const FVector SplineDir = (P1.Position - P0.Position).GetSafeNormal();
		P0.SetRotationFromForwardAndUp(SplineDir, FVector::UpVector);
		P1.SetRotationFromForwardAndUp(SplineDir, FVector::UpVector);
		Road.Points = { P0, P1 };
		Road.AdjustedPoints = Road.Points;
		BaseSnapshots.Add(MoveTemp(Road));

		TArray<FZoneLaneProfile> Filtered;
		TestTrue(TEXT("查询东边可用蓝框配比"),
			FRoadChannelizationSplitter::QueryAvailableChannelizationProfiles(
				BaseSnapshots, 0, 0,
				TArray<FZoneLaneProfile>{ Profile2In2Out, Profile3In1Out, MakeTestLaneProfile(4, 0, 350.0f) },
				Filtered));
		TestEqual(TEXT("可用配比应过滤掉纯单行道只剩 2 项"), Filtered.Num(), 2);

		FRoadEdgeChannelizationOverride Override;
		Override.IntersectionZoneIndex = 0;
		Override.EntryId = 0;
		Override.TargetEffectiveProfile = Profile3In1Out;

		TArray<FZoneShapeSnapshot> Compiled;
		FString Error;
		TestTrue(TEXT("编译单端 2进2出 -> 3进1出 渠化快照"),
			FRoadChannelizationSplitter::CompileSnapshotsWithChannelization(
				BaseSnapshots, TArray<FRoadEdgeChannelizationOverride>{ Override }, Compiled, Error));
		TestTrue(FString::Printf(TEXT("编译不应报错: %s"), *Error), Error.IsEmpty());
		TestEqual(TEXT("单端拆分后快照数应为 4（路口+红框+过渡+蓝框）"), Compiled.Num(), 4);
		TestEqual(TEXT("原有路口 ZoneIndex 保持为 0"), Compiled[0].ZoneIndex, 0);
		TestEqual(TEXT("原有红框路段 ZoneIndex 保持为 1"), Compiled[1].ZoneIndex, 1);
		TestTrue(TEXT("第 3 个快照为 2 点过渡 Polygon"), Compiled[2].IsTransitionPolygon());
		TestTrue(TEXT("第 4 个快照为蓝框 Spline"), Compiled[3].ShapeType == FZoneShapeType::Spline);

		FZoneGraphStorage Storage;
		TestTrue(FString::Printf(TEXT("TryRebuild 校验与重建通过（EndConn=%d）"), bSplineEndConnectsIntersection ? 1 : 0),
			FRoadNetworkRebuilder::TryRebuild(Compiled, Storage, Error));
		TestTrue(FString::Printf(TEXT("TryRebuild 不应报错: %s"), *Error), Error.IsEmpty());
		TestEqual(TEXT("重建后 Zone 总数为 4"), Storage.Zones.Num(), 4);
		ZoneGraphRoadNetworkRebuilderTest::CheckStorageConsistency(*this, Storage);

		// 过渡段应产出 2->3（3条） + 1->2（2条） = 5 条连接车道
		const FZoneData& TransZone = Storage.Zones[2];
		TestEqual(TEXT("过渡 Polygon 应生成 5 条连接车道（3进+2出）"), TransZone.GetLaneCount(), 5);

		// 蓝框 Spline 应有 4 条车道（3进+1出）
		const FZoneData& BlueZone = Storage.Zones[3];
		TestEqual(TEXT("蓝框段应有 4 条车道"), BlueZone.GetLaneCount(), 4);

		// 找出红框进向车道与蓝框全部车道，验证全连通
		TArray<int32> RedIncomingLanes;
		TArray<int32> BlueIncomingLanes;
		TArray<int32> BlueOutgoingLanes;
		TArray<int32> RedOutgoingLanes;

		const FZoneData& RedZone = Storage.Zones[1];
		for (int32 LaneIdx = RedZone.LanesBegin; LaneIdx < RedZone.LanesEnd; ++LaneIdx)
		{
			const FZoneLaneData& Lane = Storage.Lanes[LaneIdx];
			const bool bTowardsIntersection = (bSplineEndConnectsIntersection && Lane.StartEntryId == 0)
				|| (!bSplineEndConnectsIntersection && Lane.StartEntryId == 1);
			if (bTowardsIntersection)
			{
				RedIncomingLanes.Add(LaneIdx);
			}
			else
			{
				RedOutgoingLanes.Add(LaneIdx);
			}
		}
		for (int32 LaneIdx = BlueZone.LanesBegin; LaneIdx < BlueZone.LanesEnd; ++LaneIdx)
		{
			const FZoneLaneData& Lane = Storage.Lanes[LaneIdx];
			const bool bTowardsIntersection = (bSplineEndConnectsIntersection && Lane.StartEntryId == 0)
				|| (!bSplineEndConnectsIntersection && Lane.StartEntryId == 1);
			if (bTowardsIntersection)
			{
				BlueIncomingLanes.Add(LaneIdx);
			}
			else
			{
				BlueOutgoingLanes.Add(LaneIdx);
			}
		}

		TestEqual(TEXT("红框进向车道数应为 2"), RedIncomingLanes.Num(), 2);
		TestEqual(TEXT("红框出向车道数应为 2"), RedOutgoingLanes.Num(), 2);
		TestEqual(TEXT("蓝框进向车道数应为 3"), BlueIncomingLanes.Num(), 3);
		TestEqual(TEXT("蓝框出向车道数应为 1"), BlueOutgoingLanes.Num(), 1);

		const TSet<int32> ReachableFromRedIn = CollectReachableLanes(Storage, RedIncomingLanes);
		for (const int32 BlueIn : BlueIncomingLanes)
		{
			TestTrue(TEXT("红框进向可达蓝框所有 3 条进向车道"), ReachableFromRedIn.Contains(BlueIn));
		}

		bool bReachedIntersectionLane = false;
		const FZoneData& IntersectZone = Storage.Zones[0];
		for (int32 LaneIdx = IntersectZone.LanesBegin; LaneIdx < IntersectZone.LanesEnd; ++LaneIdx)
		{
			if (ReachableFromRedIn.Contains(LaneIdx))
			{
				bReachedIntersectionLane = true;
				break;
			}
		}
		TestTrue(TEXT("红框进向经蓝框连通进路口内部车道"), bReachedIntersectionLane);

		const TSet<int32> ReachableFromBlueOut = CollectReachableLanes(Storage, BlueOutgoingLanes);
		for (const int32 RedOut : RedOutgoingLanes)
		{
			TestTrue(TEXT("蓝框出向可达红框所有 2 条出向车道"), ReachableFromBlueOut.Contains(RedOut));
		}

		// 改回 2进2出 时退化回 2 个 Zone
		FRoadEdgeChannelizationOverride RevertOverride = Override;
		RevertOverride.TargetEffectiveProfile = Profile2In2Out;
		TArray<FZoneShapeSnapshot> Reverted;
		TestTrue(TEXT("改回 2进2出 退化编译"),
			FRoadChannelizationSplitter::CompileSnapshotsWithChannelization(
				BaseSnapshots, TArray<FRoadEdgeChannelizationOverride>{ RevertOverride }, Reverted, Error));
		TestEqual(TEXT("改回原配比后恢复为 2 个快照"), Reverted.Num(), 2);
	}

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRoadChannelizationBothEndsCurvedTest,
	"ZoneGraph.RoadNetworkRebuilder.ChannelizationBothEndsCurvedRoad",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRoadChannelizationBothEndsCurvedTest::RunTest(const FString& Parameters)
{
	const FZoneLaneProfile Profile2In2Out = MakeTestLaneProfile(2, 2, 350.0f);
	const FZoneLaneProfile Profile3In1Out = MakeTestLaneProfile(3, 1, 350.0f);

	TArray<FZoneShapeSnapshot> BaseSnapshots;
	BaseSnapshots.Add(MakeOrthoIntersectionAt(FVector::ZeroVector, 1000.0f, Profile2In2Out, 0));

	// 60m 弧线弯道连接路口 0 东边 (1000,0,0) 与路口 2 西边 (7000,0,0)
	FZoneShapeSnapshot CurvedRoad;
	CurvedRoad.ShapeType = FZoneShapeType::Spline;
	CurvedRoad.ZoneIndex = 1;
	CurvedRoad.LaneProfiles.Add(Profile2In2Out);

	FZoneShapePoint C0(FVector(1000.0f, 0.0f, 0.0f));
	C0.Type = FZoneShapePointType::Bezier;
	C0.SetRotationFromForwardAndUp(FVector::ForwardVector, FVector::UpVector);
	C0.TangentLength = 800.0f;

	FZoneShapePoint C1(FVector(4000.0f, 700.0f, 0.0f));
	C1.Type = FZoneShapePointType::AutoBezier;

	FZoneShapePoint C2(FVector(7000.0f, 0.0f, 0.0f));
	C2.Type = FZoneShapePointType::Bezier;
	C2.SetRotationFromForwardAndUp(FVector::ForwardVector, FVector::UpVector);
	C2.TangentLength = 800.0f;

	CurvedRoad.Points = { C0, C1, C2 };
	FZoneShapePoint::UpdateRotationAndTangent(CurvedRoad.Points, 1, false);
	CurvedRoad.AdjustedPoints = CurvedRoad.Points;
	BaseSnapshots.Add(MoveTemp(CurvedRoad));

	BaseSnapshots.Add(MakeOrthoIntersectionAt(FVector(8000.0f, 0.0f, 0.0f), 1000.0f, Profile2In2Out, 2));

	FRoadEdgeChannelizationOverride OverrideA;
	OverrideA.IntersectionZoneIndex = 0;
	OverrideA.EntryId = 0;
	OverrideA.TargetEffectiveProfile = Profile3In1Out;

	FRoadEdgeChannelizationOverride OverrideB;
	OverrideB.IntersectionZoneIndex = 2;
	OverrideB.EntryId = 2;
	OverrideB.TargetEffectiveProfile = Profile3In1Out;

	TArray<FZoneShapeSnapshot> Compiled;
	FString Error;
	TestTrue(TEXT("双端弯道同时渠化编译成功"),
		FRoadChannelizationSplitter::CompileSnapshotsWithChannelization(
			BaseSnapshots, TArray<FRoadEdgeChannelizationOverride>{ OverrideA, OverrideB }, Compiled, Error));
	TestEqual(TEXT("双端拆分后快照数应为 7（A + 红框 + B + 两端各2段）"), Compiled.Num(), 7);
	TestEqual(TEXT("路口 A 保持 ZoneIndex == 0"), Compiled[0].ZoneIndex, 0);
	TestEqual(TEXT("红框中段保持 ZoneIndex == 1"), Compiled[1].ZoneIndex, 1);
	TestEqual(TEXT("路口 B 保持 ZoneIndex == 2"), Compiled[2].ZoneIndex, 2);

	FZoneGraphStorage Storage;
	TestTrue(FString::Printf(TEXT("双端弯道 TryRebuild 应成功: %s"), *Error),
		FRoadNetworkRebuilder::TryRebuild(Compiled, Storage, Error));
	ZoneGraphRoadNetworkRebuilderTest::CheckStorageConsistency(*this, Storage);

	// 校验路口 A（Entry 2/3）经红框 5 段能直接开进路口 B 内部
	TArray<int32> IntersectionAIncoming;
	for (int32 LaneIdx = Storage.Zones[0].LanesBegin; LaneIdx < Storage.Zones[0].LanesEnd; ++LaneIdx)
	{
		if (Storage.Lanes[LaneIdx].EndEntryId == 0)
		{
			IntersectionAIncoming.Add(LaneIdx);
		}
	}
	TestTrue(TEXT("路口 A 存在流向东边路段内部车道"), IntersectionAIncoming.Num() > 0);
	const TSet<int32> ReachableFromA = CollectReachableLanes(Storage, IntersectionAIncoming);

	bool bReachedIntersectionB = false;
	for (int32 LaneIdx = Storage.Zones[2].LanesBegin; LaneIdx < Storage.Zones[2].LanesEnd; ++LaneIdx)
	{
		if (ReachableFromA.Contains(LaneIdx))
		{
			bReachedIntersectionB = true;
			break;
		}
	}
	TestTrue(TEXT("路口 A 东行车流经弯道双端渠化 5 段完整连通至路口 B 内部"), bReachedIntersectionB);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRoadChannelizationRejectsInvalidTest,
	"ZoneGraph.RoadNetworkRebuilder.ChannelizationRejectsInvalidOverrides",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRoadChannelizationRejectsInvalidTest::RunTest(const FString& Parameters)
{
	const FZoneLaneProfile Profile2In2Out = MakeTestLaneProfile(2, 2, 350.0f);
	const FZoneLaneProfile Profile3In1Out = MakeTestLaneProfile(3, 1, 350.0f);

	// 1. 过短道路（10m < 最小需求 18m）
	TArray<FZoneShapeSnapshot> ShortSnapshots;
	ShortSnapshots.Add(MakeOrthoIntersectionAt(FVector::ZeroVector, 1000.0f, Profile2In2Out, 0));

	FZoneShapeSnapshot ShortRoad;
	ShortRoad.ShapeType = FZoneShapeType::Spline;
	ShortRoad.ZoneIndex = 1;
	ShortRoad.LaneProfiles.Add(Profile2In2Out);
	FZoneShapePoint S0(FVector(1000.0f, 0.0f, 0.0f));
	FZoneShapePoint S1(FVector(2000.0f, 0.0f, 0.0f));
	S0.Type = FZoneShapePointType::Sharp;
	S1.Type = FZoneShapePointType::Sharp;
	ShortRoad.Points = { S0, S1 };
	ShortRoad.AdjustedPoints = ShortRoad.Points;
	ShortSnapshots.Add(ShortRoad);

	FRoadEdgeChannelizationOverride Override;
	Override.IntersectionZoneIndex = 0;
	Override.EntryId = 0;
	Override.TargetEffectiveProfile = Profile3In1Out;

	TArray<FZoneShapeSnapshot> OutCompiled;
	FString Error;
	TestFalse(TEXT("过短道路拒绝渠化拆分"),
		FRoadChannelizationSplitter::CompileSnapshotsWithChannelization(
			ShortSnapshots, TArray<FRoadEdgeChannelizationOverride>{ Override }, OutCompiled, Error));
	TestTrue(TEXT("过短道路返回明确错误信息"), Error.Contains(TEXT("too short")));

	// 2. 不兼容的单行配比
	FRoadEdgeChannelizationOverride OneWayOverride = Override;
	OneWayOverride.TargetEffectiveProfile = MakeTestLaneProfile(4, 0, 350.0f);
	TestFalse(TEXT("单行道覆写被红框兼容性校验拦截"),
		FRoadChannelizationSplitter::CompileSnapshotsWithChannelization(
			ShortSnapshots, TArray<FRoadEdgeChannelizationOverride>{ OneWayOverride }, OutCompiled, Error));

	// 3. 退化 2 点重合 Polygon 仍被 TryRebuild 拦截
	FZoneShapeSnapshot DegeneratePoly;
	DegeneratePoly.ShapeType = FZoneShapeType::Polygon;
	DegeneratePoly.ZoneIndex = 0;
	FZoneShapePoint D0(FVector::ZeroVector);
	D0.Type = FZoneShapePointType::LaneProfile;
	D0.TangentLength = Profile2In2Out.GetLanesTotalWidth() * 0.5f;
	FZoneShapePoint D1(FVector(2.0f, 0.0f, 0.0f));
	D1.Type = FZoneShapePointType::LaneProfile;
	D1.TangentLength = Profile2In2Out.GetLanesTotalWidth() * 0.5f;
	DegeneratePoly.Points = { D0, D1 };
	DegeneratePoly.AdjustedPoints = DegeneratePoly.Points;
	DegeneratePoly.LaneProfiles = { Profile2In2Out, Profile2In2Out };
	DegeneratePoly.SlotTypes.SetNum(2);

	FZoneGraphStorage DummyStorage;
	TestFalse(TEXT("两点几乎重合的退化 2 点 Polygon 被 TryRebuild 拒绝"),
		FRoadNetworkRebuilder::TryRebuild(TArray<FZoneShapeSnapshot>{ DegeneratePoly }, DummyStorage, Error));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDefaultIniLaneProfileFamiliesTest,
	"ZoneGraph.RoadNetworkRebuilder.DefaultIniLaneProfileFamiliesAreComplete",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FDefaultIniLaneProfileFamiliesTest::RunTest(const FString& Parameters)
{
	const UZoneGraphSettings* Settings = GetDefault<UZoneGraphSettings>();
	if (!TestNotNull(TEXT("UZoneGraphSettings 可访问"), Settings))
	{
		return false;
	}

	const TArray<FZoneLaneProfile>& Profiles = Settings->GetLaneProfiles();
	TMap<FName, const FZoneLaneProfile*> ByName;
	TSet<FGuid> SeenIDs;
	for (const FZoneLaneProfile& Profile : Profiles)
	{
		TestTrue(FString::Printf(TEXT("预设 %s GUID 唯一且有效"), *Profile.Name.ToString()),
			Profile.ID.IsValid() && !SeenIDs.Contains(Profile.ID));
		SeenIDs.Add(Profile.ID);
		ByName.Add(Profile.Name, &Profile);
	}

	auto VerifyBidirectionalFamily = [this, &ByName](const TCHAR* FamilyLabel, std::initializer_list<const TCHAR*> Names, const float ExpectedWidthCm)
	{
		TArray<const FZoneLaneProfile*> Family;
		for (const TCHAR* Name : Names)
		{
			const FZoneLaneProfile* const* Found = ByName.Find(FName(Name));
			if (!TestNotNull(FString::Printf(TEXT("[%s] 预设 %s 存在于 DefaultPlugins.ini"), FamilyLabel, Name), Found))
			{
				return;
			}
			TestTrue(FString::Printf(TEXT("[%s] 预设 %s 总宽应为 %.0f cm"), FamilyLabel, Name, ExpectedWidthCm),
				FMath::IsNearlyEqual((*Found)->GetLanesTotalWidth(), ExpectedWidthCm, 0.5f));
			Family.Add(*Found);
		}

		for (const FZoneLaneProfile* A : Family)
		{
			for (const FZoneLaneProfile* B : Family)
			{
				FString Reason;
				TestTrue(FString::Printf(TEXT("[%s] %s <-> %s 应可双向渠化互切"),
						FamilyLabel, *A->Name.ToString(), *B->Name.ToString()),
					FRoadChannelizationSplitter::IsProfileCompatibleWithFixedRoad(*A, *B, 1.0f, &Reason));
			}
		}
	};

	VerifyBidirectionalFamily(TEXT("10.5m 3x350"), { TEXT("2↑+1↓"), TEXT("1↑+2↓ 350") }, 1050.0f);
	VerifyBidirectionalFamily(TEXT("13.0m 4x325"), { TEXT("2↑+2↓ 325"), TEXT("3↑+1↓ 325"), TEXT("1↑+3↓ 325") }, 1300.0f);
	VerifyBidirectionalFamily(TEXT("14.0m 4x350"), { TEXT("2↑+2↓ 350"), TEXT("3↑+1↓ 350"), TEXT("1↑+3↓ 350") }, 1400.0f);
	VerifyBidirectionalFamily(TEXT("17.5m 5x350"), { TEXT("3↑+2↓"), TEXT("2↑+3↓"), TEXT("4↑+1↓ 350"), TEXT("1↑+4↓ 350") }, 1750.0f);
	VerifyBidirectionalFamily(TEXT("21.0m 6x350"), { TEXT("3↑+3↓ 350"), TEXT("4↑+2↓ 350"), TEXT("2↑+4↓ 350"), TEXT("5↑+1↓ 350"), TEXT("1↑+5↓ 350") }, 2100.0f);
	VerifyBidirectionalFamily(TEXT("22.0m 6lane"), { TEXT("3↑+3↓"), TEXT("4↑+2↓ 22m"), TEXT("2↑+4↓ 22m"), TEXT("5↑+1↓ 22m"), TEXT("1↑+5↓ 22m") }, 2200.0f);
	VerifyBidirectionalFamily(TEXT("28.0m 8x350"), { TEXT("4↑+4↓"), TEXT("5↑+3↓ 350"), TEXT("3↑+5↓ 350"), TEXT("6↑+2↓ 350"), TEXT("2↑+6↓ 350") }, 2800.0f);

	// 验证同宽 22.00m 但不同车道数的 2↑+2↓ 550 与 3↑+3↓ 互相排斥；14.00m 双向排斥 4↑/4↓ 单行
	const FZoneLaneProfile* const* P6Lane22m = ByName.Find(FName(TEXT("3↑+3↓")));
	const FZoneLaneProfile* const* P4Lane550 = ByName.Find(FName(TEXT("2↑+2↓ 550")));
	if (TestNotNull(TEXT("存在 3↑+3↓"), P6Lane22m) && TestNotNull(TEXT("存在 2↑+2↓ 550"), P4Lane550))
	{
		TestFalse(TEXT("22m 6车道家族严禁混入 4车道 550"),
			FRoadChannelizationSplitter::IsProfileCompatibleWithFixedRoad(**P6Lane22m, **P4Lane550, 1.0f, nullptr));
	}

	const FZoneLaneProfile* const* P2In2Out = ByName.Find(FName(TEXT("2↑+2↓ 350")));
	const FZoneLaneProfile* const* P4Down = ByName.Find(FName(TEXT("4↓ 350")));
	if (TestNotNull(TEXT("存在 2↑+2↓ 350"), P2In2Out) && TestNotNull(TEXT("存在 4↓ 350"), P4Down))
	{
		TestFalse(TEXT("14m 双向红框严禁混入 4↓ 350 单行"),
			FRoadChannelizationSplitter::IsProfileCompatibleWithFixedRoad(**P2In2Out, **P4Down, 1.0f, nullptr));
	}

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
