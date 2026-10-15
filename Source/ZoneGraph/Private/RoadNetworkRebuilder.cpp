// Copyright Epic Games, Inc. All Rights Reserved.

#include "RoadNetworkRebuilder.h"

#include "ZoneGraphBuilder.h"
#include "ZoneShapeUtilities.h"

namespace
{
	/** 把单个形状快照 tessellate 进 storage。
	 *  对应 FZoneGraphBuilder::AppendShapeToZoneStorage 中“从点数组到 storage”的那一段（ZoneGraphBuilder.cpp:407-455），
	 *  去掉了形状间端点吸附（:324-405）与编辑器构建数据映射（:458-470）。 */
	void AppendSnapshotToStorage(const FZoneShapeSnapshot& Snapshot, FZoneGraphStorage& OutStorage, TArray<FZoneShapeLaneInternalLink>& OutInternalLinks)
	{
		if (Snapshot.ShapeType == FZoneShapeType::Spline)
		{
			if (Snapshot.LaneProfiles.Num() == 0)
			{
				UE_LOG(LogTemp, Warning, TEXT("重建跳过：spline 快照没有 lane profile"));
				return;
			}

			FZoneLaneProfile SplineLaneProfile = Snapshot.LaneProfiles[0];
			if (Snapshot.bReverseLaneProfile)
			{
				SplineLaneProfile.ReverseLanes();
			}

			UE::ZoneShape::Utilities::TessellateSplineShape(Snapshot.Points, SplineLaneProfile, Snapshot.Tags,
				Snapshot.Transform.ToMatrixWithScale(), OutStorage, OutInternalLinks);
		}
		else if (Snapshot.ShapeType == FZoneShapeType::Polygon)
		{
			// 无 SlotTypes 的多边形在烘焙时整块跳过（ZoneGraphBuilder.cpp:440-448），这里保持一致。
			// 注意：烘焙路径在跳过之后仍会走 InBuildData 分支并用过期的 ZoneIndex 索引 Zones，那是一处越界缺陷，此处不复现。
			if (Snapshot.SlotTypes.Num() == 0)
			{
				UE_LOG(LogTemp, Warning, TEXT("重建跳过：多边形快照没有 SlotTypes"));
				return;
			}

			TArray<FZoneLaneProfile> PolyLaneProfiles = Snapshot.LaneProfiles;
			if (PolyLaneProfiles.Num() != Snapshot.Points.Num())
			{
				UE_LOG(LogTemp, Warning, TEXT("重建跳过：快照点数(%d)与 lane profile 数(%d)不一致"),
					Snapshot.Points.Num(), PolyLaneProfiles.Num());
				return;
			}

			// 逐点应用反向标记，口径与 ZoneGraphBuilder.cpp:427-439 完全一致
			for (int32 i = 0; i < Snapshot.Points.Num(); i++)
			{
				const FZoneShapePoint& Point = Snapshot.Points[i];
				bool bReverse = Point.bReverseLaneProfile;
				if (Point.LaneProfile == FZoneShapePoint::InheritLaneProfile && Snapshot.bReverseLaneProfile)
				{
					bReverse = !bReverse;
				}
				if (bReverse)
				{
					PolyLaneProfiles[i].ReverseLanes();
				}
			}

			UE::ZoneShape::Utilities::TessellatePolygonShape(Snapshot.Points, Snapshot.SlotTypes, Snapshot.PolygonRoutingType,
				PolyLaneProfiles, Snapshot.Tags, Snapshot.Transform.ToMatrixWithScale(), OutStorage, OutInternalLinks);
		}
		else
		{
			UE_LOG(LogTemp, Warning, TEXT("重建跳过：未知的形状类型 %d"), (int32)Snapshot.ShapeType);
		}
	}
}

void FRoadNetworkRebuilder::Rebuild(TConstArrayView<FZoneShapeSnapshot> Snapshots, FZoneGraphStorage& OutStorage)
{
	OutStorage.Reset();

	TArray<FZoneShapeLaneInternalLink> InternalLinks;

	for (const FZoneShapeSnapshot& Snapshot : Snapshots)
	{
		AppendSnapshotToStorage(Snapshot, OutStorage, InternalLinks);
	}

	// 所有形状的候选项一次性连接（对照 FZoneGraphBuilder::Build 的 ZoneGraphBuilder.cpp:483-496）
	FZoneGraphBuilder::ConnectLanes(InternalLinks, OutStorage);

	// 整体包围盒（对照 ZoneGraphBuilder.cpp:499-503）
	OutStorage.Bounds = FBox(ForceInit);
	for (const FZoneData& Zone : OutStorage.Zones)
	{
		OutStorage.Bounds += Zone.Bounds;
	}

	// 按 zone 边界重建 BV-tree（对照 ZoneGraphBuilder.cpp:506，以及 ZoneGraphData.cpp:99 的加载期兜底）
	OutStorage.ZoneBVTree.Build(MakeStridedView(OutStorage.Zones, &FZoneData::Bounds));
}
