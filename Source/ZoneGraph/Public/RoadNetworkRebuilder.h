// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

#include "ZoneGraphTypes.h"

/** 从作者层快照重建 ZoneGraph storage。
 *  与编辑器烘焙共用同一套实现（TessellatePolygonShape / TessellateSplineShape / FZoneGraphBuilder::FinalizeStorage），
 *  并且**使用快照里预存的吸附结果 AdjustedPoints** —— 形状间的端点对齐在烘焙时已算好存入快照，这里不重算
 *  （重算需要形状间的连接关系，运行时不存在）。AdjustedPoints 缺失时退回原始 Points。 */
class ZONEGRAPH_API FRoadNetworkRebuilder
{
public:
	/** 用快照重建 storage。
	 *  @param Snapshots  作者层数据，顺序需与烘焙时写入的一致
	 *  @param OutStorage 输出。会先 Reset（清空所有数组与 Bounds），随后重建 ZoneBVTree；
	 *                    **DataHandle 不会被修改** —— 传入已注册的 storage 时其身份得以保留。
	 *                    调用方需独占该 storage：Rebuild 自身不加 GetStorageLock()。 */
	static void Rebuild(TConstArrayView<FZoneShapeSnapshot> Snapshots, FZoneGraphStorage& OutStorage);
	static bool TryRebuild(TConstArrayView<FZoneShapeSnapshot> Snapshots, FZoneGraphStorage& OutStorage, FString& OutError);
};
