// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "ZoneGraphTypes.h"

/**
 * 运行时「红框固定 + 自动平滑过渡 + 蓝框近路口渠化」几何拆分配置。
 * 首版固定蓝框与过渡段长度，遇到极短道路时按保底最小长度自适应压缩。
 */
struct ZONEGRAPH_API FRoadChannelizationConfig
{
	/** 蓝框（近路口渠化段）默认固定长度（cm） */
	float ApproachLengthCm = 1500.0f;

	/** 自动平滑过渡段默认固定长度（cm） */
	float TransitionLengthCm = 1200.0f;

	/** 红框（固定起始段/中段）保底最小长度（cm） */
	float MinFixedTrunkLengthCm = 600.0f;

	/** 极短道路自适应压缩时蓝框允许的最小长度（cm） */
	float MinShortRoadApproachLengthCm = 600.0f;

	/** 极短道路自适应压缩时过渡段允许的最小长度（cm） */
	float MinShortRoadTransitionLengthCm = 600.0f;

	/** 按 AdjustedPoints 匹配路口边与路段端点的几何容差（cm） */
	float EndpointMatchToleranceCm = 5.0f;

	/** 校验红框与蓝框路段总宽一致时的容差（cm） */
	float TotalWidthToleranceCm = 1.0f;

	/** 用于标识过渡段 2 点 Polygon 的 ZoneGraph Tag 名称 */
	FName TransitionTagName = TEXT("RoadTransition");

	/** 用于从过渡段清除、防止被误认为路口的 Tag 名称 */
	FName IntersectionTagName = TEXT("Intersection");
};

/**
 * 单个路口边的蓝框局部渠化覆写项。
 */
struct ZONEGRAPH_API FRoadEdgeChannelizationOverride
{
	/** 目标路口在快照中的 ZoneIndex（或当 ZoneIndex==INDEX_NONE 时的快照下标） */
	int32 IntersectionZoneIndex = INDEX_NONE;

	/** 目标路口边索引（Polygon 的 PointIndex / EntryId） */
	int32 EntryId = INDEX_NONE;

	/**
	 * 站在该路口边视角（IntoPolyForward：Forward=驶入路口，Backward=驶出路口）
	 * 的蓝框目标车道配比。
	 */
	FZoneLaneProfile TargetEffectiveProfile;
};

/**
 * 纯数据层路网局部渠化拆分编译器：
 * 在不创建任何编辑器 UZoneShapeComponent 的前提下，将基础 Spline FZoneShapeSnapshot
 * 幂等编译为「红框固定段 + 2点平滑过渡 Polygon + 蓝框渠化段」，保留所有既有路口 ZoneIndex 不变，
 * 供 FRoadNetworkRebuilder::TryRebuild() 与程序化路面提取管线直接消费。
 */
class ZONEGRAPH_API FRoadChannelizationSplitter
{
public:
	/** 从 UZoneGraphSettings 按名称查找 Tag（未找到则返回 FZoneGraphTag::None）。 */
	static FZoneGraphTag FindTagByName(FName TagName);

	/** 比较两份有效 LaneProfile 是否语义等价（车道数量、宽度、方向、Tag 完全一致）。 */
	static bool AreLaneProfilesEffectivelyEqual(
		const FZoneLaneProfile& A,
		const FZoneLaneProfile& B,
		float WidthToleranceCm = 0.1f);

	/**
	 * 校验候选蓝框配比是否满足“在红框可连接限制内”：
	 * 1. 总宽与红框一致（固定路宽约束）；
	 * 2. 双方 Forward（进向）与 Backward（出向）方向存在性一致，且各自每条车道均存在 Tag 交集；
	 *    因此红框为双向时，蓝框不允许切成纯单行道（0 进或 0 出）。
	 */
	static bool IsProfileCompatibleWithFixedRoad(
		const FZoneLaneProfile& FixedEdgeViewProfile,
		const FZoneLaneProfile& CandidateEdgeViewProfile,
		float TotalWidthToleranceCm = 1.0f,
		FString* OutReason = nullptr);

	/**
	 * 根据路口边 (IntersectionZoneIndex, EntryId) 查询红框固定配比，并从 AllProfiles 中过滤出合法可选配比。
	 */
	static bool QueryAvailableChannelizationProfiles(
		TConstArrayView<FZoneShapeSnapshot> BaseSnapshots,
		int32 IntersectionZoneIndex,
		int32 EntryId,
		TConstArrayView<FZoneLaneProfile> AllProfiles,
		TArray<FZoneLaneProfile>& OutCompatibleProfiles,
		const FRoadChannelizationConfig& Config = FRoadChannelizationConfig());

	/**
	 * 将 BaseSnapshots 与蓝框覆写表幂等编译为运行时快照数组 OutCompiledSnapshots：
	 * - 未修改或蓝框配比等于红框的路段保持整段不拆分；
	 * - 发生配比变化的路段将原 Spline 下标保留给红框段，新增的 2 点过渡 Polygon 与蓝框段追加到数组末尾；
	 * - 保证所有既有路口的 ZoneIndex 严格不变，并保证接缝处 0.00cm 几何对齐。
	 */
	static bool CompileSnapshotsWithChannelization(
		TConstArrayView<FZoneShapeSnapshot> BaseSnapshots,
		TConstArrayView<FRoadEdgeChannelizationOverride> Overrides,
		TArray<FZoneShapeSnapshot>& OutCompiledSnapshots,
		FString& OutError,
		const FRoadChannelizationConfig& Config = FRoadChannelizationConfig());
};
