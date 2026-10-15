// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

#include "ZoneGraphTypes.h"

/** 从作者层快照重建 ZoneGraph storage。
 *  与编辑器烘焙共用同一套 tessellate / 连接实现（TessellatePolygonShape / TessellateSplineShape / FZoneGraphBuilder::ConnectLanes），
 *  区别仅在于不做形状间的端点吸附 —— 编辑期的端点对齐由调用方保证。 */
class ZONEGRAPH_API FRoadNetworkRebuilder
{
public:
	/** 用快照重建完整的 storage，OutStorage 会被彻底重置。
	 *  @param Snapshots  作者层数据，顺序需与烘焙时写入的一致
	 *  @param OutStorage 输出，调用后 Zones / Lanes / LanePoints / LaneLinks / Bounds / ZoneBVTree 均为新值 */
	static void Rebuild(TConstArrayView<FZoneShapeSnapshot> Snapshots, FZoneGraphStorage& OutStorage);
};
