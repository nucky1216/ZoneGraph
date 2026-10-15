// Copyright Epic Games, Inc. All Rights Reserved.

#include "RoadNetworkRebuilder.h"

#include "Engine/World.h"
#include "EngineUtils.h"
#include "HAL/IConsoleManager.h"
#include "ZoneGraphBuilder.h"
#include "ZoneGraphData.h"
#include "ZoneShapeUtilities.h"

#if WITH_EDITOR
#include "ZoneGraphDelegates.h"
#endif

namespace
{
	/** 把单个形状快照 tessellate 进 storage。
	 *  对应 FZoneGraphBuilder::AppendShapeToZoneStorage 中“从点数组到 storage”的那一段（ZoneGraphBuilder.cpp:407-455），
	 *  去掉了编辑器构建数据映射（:458-470）；形状间端点吸附不在此处做，改用快照里预先算好的 AdjustedPoints。 */
	void AppendSnapshotToStorage(const FZoneShapeSnapshot& Snapshot, FZoneGraphStorage& OutStorage, TArray<FZoneShapeLaneInternalLink>& OutInternalLinks)
	{
		// 生成一律用吸附后的点。AdjustedPoints 为空或点数对不上时（例如快照尚未由烘焙刷新）退回原始点，
		// 此时几何会与烘焙结果有偏差，RebuildCompare 会把它显形出来。
		const TConstArrayView<FZoneShapePoint> ShapePoints =
			(Snapshot.Points.Num() > 0 && Snapshot.AdjustedPoints.Num() == Snapshot.Points.Num())
				? TConstArrayView<FZoneShapePoint>(Snapshot.AdjustedPoints)
				: TConstArrayView<FZoneShapePoint>(Snapshot.Points);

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

			UE::ZoneShape::Utilities::TessellateSplineShape(ShapePoints, SplineLaneProfile, Snapshot.Tags,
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
			if (PolyLaneProfiles.Num() != ShapePoints.Num())
			{
				UE_LOG(LogTemp, Warning, TEXT("重建跳过：快照点数(%d)与 lane profile 数(%d)不一致"),
					ShapePoints.Num(), PolyLaneProfiles.Num());
				return;
			}

			// 逐点应用反向标记，口径与 ZoneGraphBuilder.cpp:427-439 完全一致
			for (int32 i = 0; i < ShapePoints.Num(); i++)
			{
				const FZoneShapePoint& Point = ShapePoints[i];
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

			UE::ZoneShape::Utilities::TessellatePolygonShape(ShapePoints, Snapshot.SlotTypes, Snapshot.PolygonRoutingType,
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

// ============================================================================
// 验证工具：把「快照重建」的结果与「编辑器烘焙」的结果逐字段比对
// ============================================================================

namespace
{
	/** 逐字段比对两份 storage，返回不一致条目数。任何一处不一致都打出可定位的日志。
	 *  位置比对用 0.1cm 容差 —— 浮点误差可接受，而端点吸附缺失造成的偏差远大于此。 */
	int32 CompareStorages(const FZoneGraphStorage& Baked, const FZoneGraphStorage& Rebuilt)
	{
		int32 Mismatches = 0;

		// 分类计数：把「几何差异」与「由几何差异派生的 link 差异」分开，便于定位根因
		int32 AttrMismatch = 0, PointRangeMismatch = 0, LinkRangeMismatch = 0, LinkMismatch = 0, ZoneBoundsMismatch = 0;
		int32 AttrSamples = 0, PointRangeSamples = 0, LinkMismatchSamples = 0;

		auto CompareCount = [&Mismatches](const TCHAR* Label, const int32 A, const int32 B)
		{
			if (A != B)
			{
				UE_LOG(LogTemp, Warning, TEXT("[重建对比] %s 数量不一致：烘焙=%d 重建=%d（差 %d）"), Label, A, B, B - A);
				++Mismatches;
			}
		};

		CompareCount(TEXT("Zones"), Baked.Zones.Num(), Rebuilt.Zones.Num());
		CompareCount(TEXT("Lanes"), Baked.Lanes.Num(), Rebuilt.Lanes.Num());
		CompareCount(TEXT("BoundaryPoints"), Baked.BoundaryPoints.Num(), Rebuilt.BoundaryPoints.Num());
		CompareCount(TEXT("LanePoints"), Baked.LanePoints.Num(), Rebuilt.LanePoints.Num());
		CompareCount(TEXT("LaneLinks"), Baked.LaneLinks.Num(), Rebuilt.LaneLinks.Num());

		// zone 包围盒：几何整体是否一致的第一手指标
		const int32 ZoneCount = FMath::Min(Baked.Zones.Num(), Rebuilt.Zones.Num());
		for (int32 i = 0; i < ZoneCount; ++i)
		{
			if (!Baked.Zones[i].Bounds.Equals(Rebuilt.Zones[i].Bounds, 1.0f))
			{
				if (ZoneBoundsMismatch++ < 5)
				{
					UE_LOG(LogTemp, Warning, TEXT("[重建对比] zone %d 包围盒不一致：烘焙=%s 重建=%s"),
						i, *Baked.Zones[i].Bounds.ToString(), *Rebuilt.Zones[i].Bounds.ToString());
				}
			}
		}

		const int32 LaneCount = FMath::Min(Baked.Lanes.Num(), Rebuilt.Lanes.Num());
		for (int32 i = 0; i < LaneCount; ++i)
		{
			const FZoneLaneData& A = Baked.Lanes[i];
			const FZoneLaneData& B = Rebuilt.Lanes[i];

			// 1) 车道自身属性（不含各类区间指针）
			if (A.StartEntryId != B.StartEntryId || A.EndEntryId != B.EndEntryId
				|| A.TurnType != B.TurnType || A.ZoneIndex != B.ZoneIndex
				|| !FMath::IsNearlyEqual(A.Width, B.Width, 0.01f)
				|| A.SourceSlotIndex != B.SourceSlotIndex
				|| A.Tags != B.Tags)
			{
				++AttrMismatch;
				if (AttrSamples++ < 5)
				{
					UE_LOG(LogTemp, Warning,
						TEXT("[重建对比] lane %d 属性不一致：烘焙{entry %d->%d turn %d zone %d width %.2f slot %d} 重建{entry %d->%d turn %d zone %d width %.2f slot %d}"),
						i,
						A.StartEntryId, A.EndEntryId, (int32)A.TurnType, A.ZoneIndex, A.Width, A.SourceSlotIndex,
						B.StartEntryId, B.EndEntryId, (int32)B.TurnType, B.ZoneIndex, B.Width, B.SourceSlotIndex);
				}
			}

			// 2) 点区间：几何差异最直接的表现
			if (A.PointsBegin != B.PointsBegin || A.PointsEnd != B.PointsEnd)
			{
				++PointRangeMismatch;
				if (PointRangeSamples++ < 5)
				{
					UE_LOG(LogTemp, Warning, TEXT("[重建对比] lane %d 点区间不一致：烘焙 %d..%d（%d 点）重建 %d..%d（%d 点）"),
						i, A.PointsBegin, A.PointsEnd, A.PointsEnd - A.PointsBegin,
						B.PointsBegin, B.PointsEnd, B.PointsEnd - B.PointsBegin);
				}
			}

			// 3) link 区间：LaneLinks 是全局数组按 lane 顺序填充，这里的不一致多半是 link 总数不同的派生结果
			if (A.LinksBegin != B.LinksBegin || A.LinksEnd != B.LinksEnd)
			{
				++LinkRangeMismatch;
			}
		}

		// 逐点位置偏差：给出最大值与超差计数，不提前退出
		const int32 PointCompareCount = FMath::Min(Baked.LanePoints.Num(), Rebuilt.LanePoints.Num());
		int32 Deviations = 0;
		float MaxDeviation = 0.0f;
		int32 MaxDeviationIndex = INDEX_NONE;
		for (int32 i = 0; i < PointCompareCount; ++i)
		{
			const float Dist = FVector::Dist(Baked.LanePoints[i], Rebuilt.LanePoints[i]);
			if (Dist > MaxDeviation)
			{
				MaxDeviation = Dist;
				MaxDeviationIndex = i;
			}
			if (Dist > 0.1f)
			{
				++Deviations;
			}
		}

		const int32 LinkCompareCount = FMath::Min(Baked.LaneLinks.Num(), Rebuilt.LaneLinks.Num());
		for (int32 i = 0; i < LinkCompareCount; ++i)
		{
			const FZoneLaneLinkData& A = Baked.LaneLinks[i];
			const FZoneLaneLinkData& B = Rebuilt.LaneLinks[i];
			if (A.DestLaneIndex != B.DestLaneIndex || A.Type != B.Type || A.Flags != B.Flags)
			{
				++LinkMismatch;
				if (LinkMismatchSamples++ < 5)
				{
					UE_LOG(LogTemp, Warning, TEXT("[重建对比] link %d 不一致：烘焙{lane %d type %d flags %d} 重建{lane %d type %d flags %d}"),
						i, A.DestLaneIndex, (int32)A.Type, A.Flags, B.DestLaneIndex, (int32)B.Type, B.Flags);
				}
			}
		}

		// 汇总：先看这一行判断问题属于哪一类
		UE_LOG(LogTemp, Warning,
			TEXT("[重建对比] 差异分类：lane属性 %d / 点区间 %d / link区间 %d / zone包围盒 %d / 点位置超差 %d（最大偏差 %.2f cm @ 点 %d）/ link内容 %d"),
			AttrMismatch, PointRangeMismatch, LinkRangeMismatch, ZoneBoundsMismatch, Deviations, MaxDeviation, MaxDeviationIndex, LinkMismatch);

		if (Deviations > 0)
		{
			int32 Printed = 0;
			for (int32 i = 0; i < PointCompareCount && Printed < 5; ++i)
			{
				const float Dist = FVector::Dist(Baked.LanePoints[i], Rebuilt.LanePoints[i]);
				if (Dist > 0.1f)
				{
					UE_LOG(LogTemp, Warning, TEXT("[重建对比] LanePoint %d 偏差 %.2f cm：烘焙=%s 重建=%s"),
						i, Dist, *Baked.LanePoints[i].ToString(), *Rebuilt.LanePoints[i].ToString());
					++Printed;
				}
			}
		}

		Mismatches += AttrMismatch + PointRangeMismatch + ZoneBoundsMismatch + Deviations;
		return Mismatches;
	}

	/** 对世界里的每个 AZoneGraphData 执行一次「快照重建 vs 烘焙结果」的比对。 */
	void CompareAllZoneGraphData(UWorld* World)
	{
		if (!World)
		{
			UE_LOG(LogTemp, Warning, TEXT("[重建对比] 没有有效的 World"));
			return;
		}

		int32 NumData = 0;
		for (TActorIterator<AZoneGraphData> It(World); It; ++It)
		{
			AZoneGraphData* Data = *It;
			++NumData;

			FZoneGraphStorage Rebuilt;
			FRoadNetworkRebuilder::Rebuild(Data->GetShapeSnapshots(), Rebuilt);

			// storage 可能正被渲染线程读取，用与 AZoneGraphDrawActor 同一把锁访问
			FScopeLock Lock(&Data->GetStorageLock());
			const FZoneGraphStorage& Baked = Data->GetStorage();
			const int32 Mismatches = CompareStorages(Baked, Rebuilt);

			UE_LOG(LogTemp, Warning,
				TEXT("[重建对比] %s：快照 %d 个形状 | 烘焙 %d zone / %d lane / %d link | 重建 %d zone / %d lane / %d link | 不一致 %d 处"),
				*Data->GetName(),
				Data->GetShapeSnapshots().Num(),
				Baked.Zones.Num(), Baked.Lanes.Num(), Baked.LaneLinks.Num(),
				Rebuilt.Zones.Num(), Rebuilt.Lanes.Num(), Rebuilt.LaneLinks.Num(),
				Mismatches);
		}

		if (NumData == 0)
		{
			UE_LOG(LogTemp, Warning, TEXT("[重建对比] 当前世界没有 AZoneGraphData"));
		}
	}
}

// 重建 + 逐字段比对。在关卡里执行 ZoneGraph.RebuildCompare，结果看 Output Log
static FAutoConsoleCommandWithWorld GRebuildCompareCommand(
	TEXT("ZoneGraph.RebuildCompare"),
	TEXT("从作者层快照重建 ZoneGraph storage，并与当前烘焙结果逐字段比对"),
	FConsoleCommandWithWorldDelegate::CreateStatic(&CompareAllZoneGraphData));

#if WITH_EDITOR
// 强制重新烘焙路网。烘焙会顺带把作者层数据写进 AZoneGraphData::ShapeSnapshots，比对前需要先跑一次。
// 走 UE::ZoneGraphDelegates::OnZoneGraphRequestRebuild（UZoneGraphSubsystem 在 ZoneGraphSubsystem.cpp:200 响应它并强制重建），
// 而不是 UZoneGraphSubsystem::RebuildGraph —— 后者是 protected。
static FAutoConsoleCommandWithWorld GRebuildSnapshotsCommand(
	TEXT("ZoneGraph.RebuildSnapshots"),
	TEXT("强制重新烘焙 ZoneGraph，并刷新 AZoneGraphData 上的作者层快照"),
	FConsoleCommandWithWorldDelegate::CreateStatic([](UWorld* World)
	{
		if (!World)
		{
			return;
		}

		UE::ZoneGraphDelegates::OnZoneGraphRequestRebuild.Broadcast();
		UE_LOG(LogTemp, Warning, TEXT("[重建对比] 已请求强制重新烘焙 ZoneGraph，作者层快照应已刷新"));
	}));
#endif // WITH_EDITOR
