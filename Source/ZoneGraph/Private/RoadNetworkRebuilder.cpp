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

		// 退化输入守卫：FlattenSplineSegments 第一件事就是取 Points[0]（ZoneShapeUtilities.cpp:634），
		// CalculateEdgeNormals 还要求 Points.Num() > 1（:716），点数不足会直接越界崩溃。
		// 烘焙路径同样会崩（既有缺陷），但重建是运行时入口、输入将来来自存档或编辑模型，必须自己拦住。
		if (Snapshot.ShapeType == FZoneShapeType::Spline && ShapePoints.Num() < 2)
		{
			UE_LOG(LogTemp, Warning, TEXT("重建跳过：spline 快照点数不足（%d < 2）"), ShapePoints.Num());
			return;
		}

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
			if (Snapshot.SlotTypes.Num() == 0)
			{
				UE_LOG(LogTemp, Warning, TEXT("重建跳过：多边形快照没有 SlotTypes"));
				return;
			}

			if (Snapshot.LaneProfiles.Num() != ShapePoints.Num())
			{
				UE_LOG(LogTemp, Warning, TEXT("重建跳过：快照点数(%d)与 lane profile 数(%d)不一致"),
					ShapePoints.Num(), Snapshot.LaneProfiles.Num());
				return;
			}

			// 逐点取「实际生效的 profile」（已按反向标记处理）。口径与烘焙一致
			//（ZoneGraphBuilder.cpp:427-439 做的就是这件事），现在统一收敛到
			// FZoneShapeSnapshot::GetEffectiveLaneProfile()，避免两处逻辑漂移。
			TArray<FZoneLaneProfile> PolyLaneProfiles;
			PolyLaneProfiles.Reserve(ShapePoints.Num());
			for (int32 i = 0; i < ShapePoints.Num(); i++)
			{
				PolyLaneProfiles.Add(Snapshot.GetEffectiveLaneProfile(i));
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

	if (Snapshots.Num() == 0)
	{
		// 静默产出空 storage 是危险的：将来提交流程若拿它替换运行时 storage，整个路网会无声消失。
		UE_LOG(LogTemp, Warning,
			TEXT("重建：快照为空，产出空 storage。若这不是预期输入，说明该 AZoneGraphData 的 ShapeSnapshots 尚未由烘焙刷新。"));
	}

	TArray<FZoneShapeLaneInternalLink> InternalLinks;

	for (const FZoneShapeSnapshot& Snapshot : Snapshots)
	{
		AppendSnapshotToStorage(Snapshot, OutStorage, InternalLinks);
	}

	// 与烘焙路径共用同一段收尾逻辑（连接 → 包围盒 → BV-tree），保证两条路径产出的 storage 同构
	FZoneGraphBuilder::FinalizeStorage(InternalLinks, OutStorage);
}

namespace
{
	bool ValidateSnapshotsForPublication(TConstArrayView<FZoneShapeSnapshot> Snapshots, FString& OutError)
	{
		if (Snapshots.Num() == 0)
		{
			OutError = TEXT("No shape snapshots are available; rebuild the ZoneGraph in the editor first.");
			return false;
		}

		for (int32 SnapshotIndex = 0; SnapshotIndex < Snapshots.Num(); ++SnapshotIndex)
		{
			const FZoneShapeSnapshot& Snapshot = Snapshots[SnapshotIndex];
			const int32 NumPoints = Snapshot.Points.Num();
			auto Fail = [&OutError, SnapshotIndex](const TCHAR* Reason)
			{
				OutError = FString::Printf(TEXT("Snapshot %d: %s"), SnapshotIndex, Reason);
				return false;
			};

			if (Snapshot.ZoneIndex != SnapshotIndex)
			{
				return Fail(TEXT("zone mapping is missing or does not match snapshot order"));
			}
			if (Snapshot.AdjustedPoints.Num() != NumPoints)
			{
				return Fail(TEXT("adjusted points are missing or do not match the authored points"));
			}
			if (Snapshot.Transform.ContainsNaN())
			{
				return Fail(TEXT("transform contains a non-finite value"));
			}

			for (int32 PointIndex = 0; PointIndex < NumPoints; ++PointIndex)
			{
				const FZoneShapePoint& Point = Snapshot.Points[PointIndex];
				const FZoneShapePoint& AdjustedPoint = Snapshot.AdjustedPoints[PointIndex];
				if (Point.Type != AdjustedPoint.Type || Point.LaneProfile != AdjustedPoint.LaneProfile
					|| Point.bReverseLaneProfile != AdjustedPoint.bReverseLaneProfile)
				{
					return Fail(TEXT("adjusted point metadata does not match the authored point"));
				}
				if (Point.Position.ContainsNaN() || AdjustedPoint.Position.ContainsNaN()
					|| Point.Rotation.ContainsNaN() || AdjustedPoint.Rotation.ContainsNaN()
					|| !FMath::IsFinite(Point.TangentLength) || !FMath::IsFinite(AdjustedPoint.TangentLength))
				{
					return Fail(TEXT("shape points contain a non-finite value"));
				}
			}

			for (const FZoneLaneProfile& Profile : Snapshot.LaneProfiles)
			{
				for (const FZoneLaneDesc& Lane : Profile.Lanes)
				{
					if (!FMath::IsFinite(Lane.Width) || Lane.Width <= 0.0f)
					{
						return Fail(TEXT("lane profile contains a non-positive or non-finite width"));
					}
				}
			}

			if (Snapshot.ShapeType == FZoneShapeType::Spline)
			{
				if (NumPoints < 2 || Snapshot.LaneProfiles.Num() != 1)
				{
					return Fail(TEXT("a spline needs at least two points and exactly one lane profile"));
				}
			}
			else if (Snapshot.ShapeType == FZoneShapeType::Polygon)
			{
				const bool bValidTwoPointTransition = (NumPoints == 2)
					&& Snapshot.Points[0].Type == FZoneShapePointType::LaneProfile
					&& Snapshot.Points[1].Type == FZoneShapePointType::LaneProfile
					&& FVector::DistSquared(Snapshot.AdjustedPoints[0].Position, Snapshot.AdjustedPoints[1].Position) > FMath::Square(10.0f);

				if ((NumPoints < 3 && !bValidTwoPointTransition) || NumPoints > MAX_uint16
					|| Snapshot.LaneProfiles.Num() != NumPoints || Snapshot.SlotTypes.IsEmpty())
				{
					return Fail(TEXT("polygon points, lane profiles, or slot arrays are incomplete"));
				}

				for (int32 PointIndex = 0; PointIndex < NumPoints; ++PointIndex)
				{
					if (Snapshot.Points[PointIndex].Type != FZoneShapePointType::LaneProfile)
					{
						continue;
					}

					const FZoneLaneProfile Profile = Snapshot.GetEffectiveLaneProfile(PointIndex);
					int32 ForwardLaneCount = 0;
					for (const FZoneLaneDesc& Lane : Profile.Lanes)
					{
						ForwardLaneCount += Lane.Direction == EZoneLaneDirection::Forward ? 1 : 0;
					}
					const TArray<FSlotInfor>* LaneSlots = Snapshot.SlotTypes.IsValidIndex(PointIndex)
						? &Snapshot.SlotTypes[PointIndex].LaneSlots : nullptr;
					for (int32 SlotIndex = 0; LaneSlots != nullptr && SlotIndex < FMath::Min(ForwardLaneCount, LaneSlots->Num()); ++SlotIndex)
					{
						const FSlotInfor& Slot = (*LaneSlots)[SlotIndex];
						if (Slot.bIsConfigured && !Slot.bUseCustomDestination && !FSlotInfor::IsValidTurnMask(Slot.AllowedTurns))
						{
							return Fail(TEXT("entry slot contains an invalid turn mask"));
						}
					}
					const float HalfWidth = Profile.GetLanesTotalWidth() * 0.5f;
					if (!FMath::IsNearlyEqual(Snapshot.Points[PointIndex].TangentLength, HalfWidth, 0.1f)
						|| !FMath::IsNearlyEqual(Snapshot.AdjustedPoints[PointIndex].TangentLength, HalfWidth, 0.1f))
					{
						return Fail(TEXT("entry geometry width does not match its lane profile"));
					}
				}
			}
			else
			{
				return Fail(TEXT("unknown shape type"));
			}
		}

		return true;
	}

	bool ValidateStorageForPublication(const FZoneGraphStorage& Storage, const int32 ExpectedZones, FString& OutError)
	{
		if (Storage.Zones.Num() != ExpectedZones || !Storage.Bounds.IsValid
			|| Storage.Bounds.Min.ContainsNaN() || Storage.Bounds.Max.ContainsNaN())
		{
			OutError = TEXT("Rebuilt zone count or overall bounds are invalid.");
			return false;
		}
		if (Storage.Lanes.IsEmpty())
		{
			OutError = TEXT("Rebuilt graph contains no lanes; publication requires at least one lane.");
			return false;
		}
		if (Storage.LanePoints.Num() != Storage.LaneUpVectors.Num()
			|| Storage.LanePoints.Num() != Storage.LaneTangentVectors.Num()
			|| Storage.LanePoints.Num() != Storage.LanePointProgressions.Num())
		{
			OutError = TEXT("Rebuilt lane point arrays have different lengths.");
			return false;
		}
		for (int32 ZoneIndex = 0; ZoneIndex < Storage.Zones.Num(); ++ZoneIndex)
		{
			const FZoneData& Zone = Storage.Zones[ZoneIndex];
			if (Zone.BoundaryPointsBegin < 0 || Zone.BoundaryPointsBegin > Zone.BoundaryPointsEnd
				|| Zone.BoundaryPointsEnd > Storage.BoundaryPoints.Num()
				|| Zone.LanesBegin < 0 || Zone.LanesBegin > Zone.LanesEnd || Zone.LanesEnd > Storage.Lanes.Num()
				|| !Zone.Bounds.IsValid || Zone.Bounds.Min.ContainsNaN() || Zone.Bounds.Max.ContainsNaN())
			{
				OutError = FString::Printf(TEXT("Rebuilt zone %d has invalid ranges or bounds."), ZoneIndex);
				return false;
			}
		}
		for (int32 LaneIndex = 0; LaneIndex < Storage.Lanes.Num(); ++LaneIndex)
		{
			const FZoneLaneData& Lane = Storage.Lanes[LaneIndex];
			if (!Storage.Zones.IsValidIndex(Lane.ZoneIndex) || Lane.PointsBegin < 0
				|| Lane.PointsEnd - Lane.PointsBegin < 2 || Lane.PointsEnd > Storage.LanePoints.Num()
				|| Lane.LinksBegin < 0 || Lane.LinksBegin > Lane.LinksEnd || Lane.LinksEnd > Storage.LaneLinks.Num())
			{
				OutError = FString::Printf(TEXT("Rebuilt lane %d has invalid ranges or zone index."), LaneIndex);
				return false;
			}
		}
		for (const FZoneLaneLinkData& Link : Storage.LaneLinks)
		{
			if (!Storage.Lanes.IsValidIndex(Link.DestLaneIndex))
			{
				OutError = TEXT("A rebuilt lane link has an invalid destination.");
				return false;
			}
		}
		for (int32 PointIndex = 0; PointIndex < Storage.LanePoints.Num(); ++PointIndex)
		{
			if (Storage.LanePoints[PointIndex].ContainsNaN() || Storage.LaneUpVectors[PointIndex].ContainsNaN()
				|| Storage.LaneTangentVectors[PointIndex].ContainsNaN()
				|| !FMath::IsFinite(Storage.LanePointProgressions[PointIndex]))
			{
				OutError = FString::Printf(TEXT("Rebuilt lane point %d contains a non-finite value."), PointIndex);
				return false;
			}
		}
		return true;
	}
}

bool FRoadNetworkRebuilder::TryRebuild(TConstArrayView<FZoneShapeSnapshot> Snapshots, FZoneGraphStorage& OutStorage, FString& OutError)
{
	OutError.Reset();
	if (!ValidateSnapshotsForPublication(Snapshots, OutError))
	{
		return false;
	}

	FZoneGraphStorage Rebuilt;
	Rebuild(Snapshots, Rebuilt);
	if (!ValidateStorageForPublication(Rebuilt, Snapshots.Num(), OutError))
	{
		return false;
	}

	Rebuilt.DataHandle = OutStorage.DataHandle;
	OutStorage = MoveTemp(Rebuilt);
	return true;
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

		// 上向量 / 切向量：与 LanePoints 同批添加（Tessellate 内部填），只比数量会漏掉真实差异，
		// 而它们是车辆朝向与渲染朝向的来源。这里逐点比内容。
		int32 UpDeviations = 0, TangentDeviations = 0;
		const int32 UpCompareCount = FMath::Min(Baked.LaneUpVectors.Num(), Rebuilt.LaneUpVectors.Num());
		for (int32 i = 0; i < UpCompareCount; ++i)
		{
			if (!Baked.LaneUpVectors[i].Equals(Rebuilt.LaneUpVectors[i], 0.1f))
			{
				++UpDeviations;
			}
		}
		const int32 TangentCompareCount = FMath::Min(Baked.LaneTangentVectors.Num(), Rebuilt.LaneTangentVectors.Num());
		for (int32 i = 0; i < TangentCompareCount; ++i)
		{
			if (!Baked.LaneTangentVectors[i].Equals(Rebuilt.LaneTangentVectors[i], 0.1f))
			{
				++TangentDeviations;
			}
		}

		// zone 边界点与 lane 进度：同样补内容比对
		int32 BoundaryDeviations = 0, ProgressionDeviations = 0;
		const int32 BoundaryCompareCount = FMath::Min(Baked.BoundaryPoints.Num(), Rebuilt.BoundaryPoints.Num());
		for (int32 i = 0; i < BoundaryCompareCount; ++i)
		{
			if (!Baked.BoundaryPoints[i].Equals(Rebuilt.BoundaryPoints[i], 0.1f))
			{
				++BoundaryDeviations;
			}
		}
		const int32 ProgressionCompareCount = FMath::Min(Baked.LanePointProgressions.Num(), Rebuilt.LanePointProgressions.Num());
		for (int32 i = 0; i < ProgressionCompareCount; ++i)
		{
			if (!FMath::IsNearlyEqual(Baked.LanePointProgressions[i], Rebuilt.LanePointProgressions[i], 0.1f))
			{
				++ProgressionDeviations;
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

		// 汇总：先看这一行判断问题属于哪一类。
		// **所有分类都必须计入 Mismatches** —— 否则会出现「汇总报 0 处但实际有差异」的假绿，
		// 而这条汇总数字正是验收判据本身（本工具曾经漏算 link 两类，已修）。
		UE_LOG(LogTemp, Warning,
			TEXT("[重建对比] 差异分类：lane属性 %d / 点区间 %d / link区间 %d / zone包围盒 %d / 点位置 %d / 上向量 %d / 切向量 %d / 边界点 %d / 进度 %d / link内容 %d（最大点偏差 %.2f cm @ 点 %d）"),
			AttrMismatch, PointRangeMismatch, LinkRangeMismatch, ZoneBoundsMismatch,
			Deviations, UpDeviations, TangentDeviations, BoundaryDeviations, ProgressionDeviations, LinkMismatch,
			MaxDeviation, MaxDeviationIndex);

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

		Mismatches += AttrMismatch + PointRangeMismatch + LinkRangeMismatch + ZoneBoundsMismatch
			+ Deviations + UpDeviations + TangentDeviations + BoundaryDeviations + ProgressionDeviations + LinkMismatch;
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
