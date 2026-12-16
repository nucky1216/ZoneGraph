// Copyright Epic Games, Inc. All Rights Reserved.

#include "RoadChannelizationSplitter.h"

#include "ZoneGraphSettings.h"
#include "ZoneShapeUtilities.h"

namespace
{
	const TArray<FZoneShapePoint>& GetMatchPoints(const FZoneShapeSnapshot& Snapshot)
	{
		return (Snapshot.AdjustedPoints.Num() == Snapshot.Points.Num() && Snapshot.AdjustedPoints.Num() > 0)
			? Snapshot.AdjustedPoints
			: Snapshot.Points;
	}

	int32 ResolveSnapshotIndexByZone(TConstArrayView<FZoneShapeSnapshot> Snapshots, const int32 ZoneIndex)
	{
		for (int32 Index = 0; Index < Snapshots.Num(); ++Index)
		{
			if (Snapshots[Index].ZoneIndex == ZoneIndex)
			{
				return Index;
			}
		}
		if (Snapshots.IsValidIndex(ZoneIndex))
		{
			return ZoneIndex;
		}
		return INDEX_NONE;
	}

	FZoneLaneProfile MakeReversedProfile(FZoneLaneProfile Profile)
	{
		Profile.ReverseLanes();
		return Profile;
	}

	FZoneLaneProfile ResolveSplineEffectiveProfile(const FZoneShapeSnapshot& SplineSnapshot)
	{
		if (SplineSnapshot.LaneProfiles.IsEmpty())
		{
			return FZoneLaneProfile();
		}
		FZoneLaneProfile Effective = SplineSnapshot.LaneProfiles[0];
		if (SplineSnapshot.bReverseLaneProfile)
		{
			Effective.ReverseLanes();
		}
		return Effective;
	}

	FZoneLaneProfile ConvertEdgeViewToStoredProfile(const FZoneShapeSnapshot& PolySnapshot, const int32 EntryId, const FZoneLaneProfile& EdgeViewProfile)
	{
		FZoneLaneProfile Stored = EdgeViewProfile;
		if (PolySnapshot.Points.IsValidIndex(EntryId))
		{
			const FZoneShapePoint& Point = PolySnapshot.Points[EntryId];
			bool bReverse = Point.bReverseLaneProfile;
			if (Point.LaneProfile == FZoneShapePoint::InheritLaneProfile && PolySnapshot.bReverseLaneProfile)
			{
				bReverse = !bReverse;
			}
			if (bReverse)
			{
				Stored.ReverseLanes();
			}
		}
		return Stored;
	}

	struct FCubicBezierSpan
	{
		FVector P0 = FVector::ZeroVector;
		FVector P1 = FVector::ZeroVector;
		FVector P2 = FVector::ZeroVector;
		FVector P3 = FVector::ZeroVector;
		FVector StartUp = FVector::UpVector;
		FVector EndUp = FVector::UpVector;
		TArray<float> CumulativeArcCm; // SamplesPerSpan + 1 个采样点（t = i / SamplesPerSpan）
		float StartArcCm = 0.0f;
		float EndArcCm = 0.0f;
		bool bIsStraight = false;
	};

	struct FSplineCurveEvaluator
	{
		static constexpr int32 SamplesPerSpan = 32;

		TArray<FCubicBezierSpan> Spans;
		float TotalLengthCm = 0.0f;

		bool BuildFromSnapshot(const FZoneShapeSnapshot& SplineSnapshot)
		{
			Spans.Reset();
			TotalLengthCm = 0.0f;

			if (SplineSnapshot.ShapeType != FZoneShapeType::Spline)
			{
				return false;
			}

			const TArray<FZoneShapePoint>& SourcePoints = GetMatchPoints(SplineSnapshot);
			if (SourcePoints.Num() < 2)
			{
				return false;
			}

			const FMatrix LocalToWorld = SplineSnapshot.Transform.ToMatrixWithScale();
			const int32 NumSpans = SourcePoints.Num() - 1;
			Spans.Reserve(NumSpans);

			float RunningArcCm = 0.0f;
			for (int32 SpanIdx = 0; SpanIdx < NumSpans; ++SpanIdx)
			{
				const FZoneShapePoint& PtA = SourcePoints[SpanIdx];
				const FZoneShapePoint& PtB = SourcePoints[SpanIdx + 1];

				FCubicBezierSpan Span;
				UE::ZoneShape::Utilities::GetCubicBezierPointsFromShapeSegment(
					PtA, PtB, LocalToWorld, Span.P0, Span.P1, Span.P2, Span.P3);

				Span.StartUp = FVector(LocalToWorld.TransformVector(PtA.Rotation.RotateVector(FVector::UpVector))).GetSafeNormal(UE_SMALL_NUMBER, FVector::UpVector);
				Span.EndUp = FVector(LocalToWorld.TransformVector(PtB.Rotation.RotateVector(FVector::UpVector))).GetSafeNormal(UE_SMALL_NUMBER, FVector::UpVector);

				const FVector Chord = Span.P3 - Span.P0;
				const float ChordLen = Chord.Size();
				const FVector ChordDir = ChordLen > KINDA_SMALL_NUMBER ? (Chord / ChordLen) : FVector::ForwardVector;
				auto IsHandleCollinear = [&ChordDir](const FVector& Handle)
				{
					const float HandleLen = Handle.Size();
					if (HandleLen <= 0.1f)
					{
						return true;
					}
					const FVector HandleDir = Handle / HandleLen;
					return FVector::DotProduct(HandleDir, ChordDir) >= 0.9995f;
				};
				Span.bIsStraight = IsHandleCollinear(Span.P1 - Span.P0)
					&& IsHandleCollinear(Span.P3 - Span.P2)
					&& FVector::DistSquared(Span.StartUp, Span.EndUp) < 1e-4f;

				Span.StartArcCm = RunningArcCm;
				Span.CumulativeArcCm.SetNumUninitialized(SamplesPerSpan + 1);
				Span.CumulativeArcCm[0] = RunningArcCm;

				FVector PrevPos = Span.P0;
				for (int32 Step = 1; Step <= SamplesPerSpan; ++Step)
				{
					const float T = static_cast<float>(Step) / static_cast<float>(SamplesPerSpan);
					const FVector Pos = EvalBezierPos(Span.P0, Span.P1, Span.P2, Span.P3, T);
					RunningArcCm += FVector::Dist(PrevPos, Pos);
					Span.CumulativeArcCm[Step] = RunningArcCm;
					PrevPos = Pos;
				}
				Span.EndArcCm = RunningArcCm;
				Spans.Add(MoveTemp(Span));
			}

			TotalLengthCm = RunningArcCm;
			return TotalLengthCm > 1.0f;
		}

		static FVector EvalBezierPos(const FVector& P0, const FVector& P1, const FVector& P2, const FVector& P3, const float T)
		{
			const float U = 1.0f - T;
			return (U * U * U) * P0
				+ (3.0f * U * U * T) * P1
				+ (3.0f * U * T * T) * P2
				+ (T * T * T) * P3;
		}

		static FVector EvalBezierTangent(const FVector& P0, const FVector& P1, const FVector& P2, const FVector& P3, const float T)
		{
			const float U = 1.0f - T;
			FVector Deriv = 3.0f * (U * U) * (P1 - P0)
				+ 6.0f * U * T * (P2 - P1)
				+ 3.0f * (T * T) * (P3 - P2);
			if (Deriv.IsNearlyZero())
			{
				Deriv = (P3 - P0);
			}
			return Deriv.GetSafeNormal(UE_SMALL_NUMBER, FVector::ForwardVector);
		}

		static void SplitBezierSubSegment(
			const FVector& P0, const FVector& P1, const FVector& P2, const FVector& P3,
			const float T0, const float T1,
			FVector& OutQ0, FVector& OutQ1, FVector& OutQ2, FVector& OutQ3)
		{
			// 先在 T0 切取右侧 [T0, 1]，再把新参数 U1 = (T1 - T0) / (1 - T0) 切取左侧 [0, U1]
			auto SplitAt = [](
				const FVector& A0, const FVector& A1, const FVector& A2, const FVector& A3, const float T,
				FVector& Left0, FVector& Left1, FVector& Left2, FVector& Left3,
				FVector& Right0, FVector& Right1, FVector& Right2, FVector& Right3)
			{
				const FVector B0 = FMath::Lerp(A0, A1, T);
				const FVector B1 = FMath::Lerp(A1, A2, T);
				const FVector B2 = FMath::Lerp(A2, A3, T);
				const FVector C0 = FMath::Lerp(B0, B1, T);
				const FVector C1 = FMath::Lerp(B1, B2, T);
				const FVector D0 = FMath::Lerp(C0, C1, T);

				Left0 = A0; Left1 = B0; Left2 = C0; Left3 = D0;
				Right0 = D0; Right1 = C1; Right2 = B2; Right3 = A3;
			};

			FVector L0, L1, L2, L3, R0, R1, R2, R3;
			SplitAt(P0, P1, P2, P3, T0, L0, L1, L2, L3, R0, R1, R2, R3);

			const float Denom = 1.0f - T0;
			const float LocalT1 = (Denom > KINDA_SMALL_NUMBER) ? FMath::Clamp((T1 - T0) / Denom, 0.0f, 1.0f) : 1.0f;
			FVector Dummy0, Dummy1, Dummy2, Dummy3;
			SplitAt(R0, R1, R2, R3, LocalT1, OutQ0, OutQ1, OutQ2, OutQ3, Dummy0, Dummy1, Dummy2, Dummy3);
		}

		void LocateArcLength(float ArcCm, int32& OutSpanIdx, float& OutT) const
		{
			ArcCm = FMath::Clamp(ArcCm, 0.0f, TotalLengthCm);
			OutSpanIdx = 0;
			for (int32 i = 0; i < Spans.Num(); ++i)
			{
				if (ArcCm <= Spans[i].EndArcCm || i == Spans.Num() - 1)
				{
					OutSpanIdx = i;
					break;
				}
			}

			const FCubicBezierSpan& Span = Spans[OutSpanIdx];
			if (ArcCm <= Span.StartArcCm)
			{
				OutT = 0.0f;
				return;
			}
			if (ArcCm >= Span.EndArcCm)
			{
				OutT = 1.0f;
				return;
			}

			for (int32 Step = 0; Step < SamplesPerSpan; ++Step)
			{
				const float A0 = Span.CumulativeArcCm[Step];
				const float A1 = Span.CumulativeArcCm[Step + 1];
				if (ArcCm <= A1 || Step == SamplesPerSpan - 1)
				{
					const float SegLen = A1 - A0;
					const float Alpha = (SegLen > KINDA_SMALL_NUMBER) ? FMath::Clamp((ArcCm - A0) / SegLen, 0.0f, 1.0f) : 0.0f;
					OutT = (static_cast<float>(Step) + Alpha) / static_cast<float>(SamplesPerSpan);
					return;
				}
			}
			OutT = 1.0f;
		}

		void EvalAtArcLength(const float ArcCm, FVector& OutPos, FVector& OutTangent, FVector& OutUp) const
		{
			int32 SpanIdx = 0;
			float T = 0.0f;
			LocateArcLength(ArcCm, SpanIdx, T);
			const FCubicBezierSpan& Span = Spans[SpanIdx];
			OutPos = EvalBezierPos(Span.P0, Span.P1, Span.P2, Span.P3, T);
			OutTangent = EvalBezierTangent(Span.P0, Span.P1, Span.P2, Span.P3, T);
			OutUp = FMath::Lerp(Span.StartUp, Span.EndUp, T).GetSafeNormal(UE_SMALL_NUMBER, FVector::UpVector);
		}

		FZoneShapeSnapshot ExtractSubSplineSnapshot(
			const float StartArcCm,
			const float EndArcCm,
			const FZoneLaneProfile& EffectiveProfile,
			const FZoneGraphTagMask Tags,
			const int32 ZoneIndex) const
		{
			FZoneShapeSnapshot Out;
			Out.ShapeType = FZoneShapeType::Spline;
			Out.LaneProfiles.Add(EffectiveProfile);
			Out.bReverseLaneProfile = false;
			Out.Tags = Tags;
			Out.Transform = FTransform::Identity;
			Out.ZoneIndex = ZoneIndex;

			int32 SpanStart = 0, SpanEnd = 0;
			float TStart = 0.0f, TEnd = 1.0f;
			LocateArcLength(StartArcCm, SpanStart, TStart);
			LocateArcLength(EndArcCm, SpanEnd, TEnd);

			bool bAllStraight = true;
			for (int32 s = SpanStart; s <= SpanEnd; ++s)
			{
				if (!Spans[s].bIsStraight)
				{
					bAllStraight = false;
					break;
				}
			}

			// 直线快速路径：仅首尾 2 个 Sharp 点，保证 0.00cm 偏差
			if (bAllStraight)
			{
				FVector PosA, TanA, UpA;
				FVector PosB, TanB, UpB;
				EvalAtArcLength(StartArcCm, PosA, TanA, UpA);
				EvalAtArcLength(EndArcCm, PosB, TanB, UpB);

				FZoneShapePoint PtA(PosA);
				PtA.Type = FZoneShapePointType::Sharp;
				PtA.SetRotationFromForwardAndUp(TanA, UpA);
				PtA.TangentLength = 0.0f;

				FZoneShapePoint PtB(PosB);
				PtB.Type = FZoneShapePointType::Sharp;
				PtB.SetRotationFromForwardAndUp(TanB, UpB);
				PtB.TangentLength = 0.0f;

				Out.Points = { PtA, PtB };
				Out.AdjustedPoints = Out.Points;
				return Out;
			}

			// 单跨曲线：De Casteljau 精确一分为二，2 个 Bezier 点 0 误差复现
			if (SpanStart == SpanEnd)
			{
				const FCubicBezierSpan& Span = Spans[SpanStart];
				FVector Q0, Q1, Q2, Q3;
				SplitBezierSubSegment(Span.P0, Span.P1, Span.P2, Span.P3, TStart, TEnd, Q0, Q1, Q2, Q3);

				const FVector UpA = FMath::Lerp(Span.StartUp, Span.EndUp, TStart).GetSafeNormal(UE_SMALL_NUMBER, FVector::UpVector);
				const FVector UpB = FMath::Lerp(Span.StartUp, Span.EndUp, TEnd).GetSafeNormal(UE_SMALL_NUMBER, FVector::UpVector);

				const FVector H0 = Q1 - Q0;
				const float H0Len = H0.Size();
				const FVector TanA = (H0Len > 0.1f) ? (H0 / H0Len) : EvalBezierTangent(Span.P0, Span.P1, Span.P2, Span.P3, TStart);

				const FVector H1 = Q3 - Q2;
				const float H1Len = H1.Size();
				const FVector TanB = (H1Len > 0.1f) ? (H1 / H1Len) : EvalBezierTangent(Span.P0, Span.P1, Span.P2, Span.P3, TEnd);

				FZoneShapePoint PtA(Q0);
				PtA.Type = (H0Len > 0.1f) ? FZoneShapePointType::Bezier : FZoneShapePointType::Sharp;
				PtA.SetRotationFromForwardAndUp(TanA, UpA);
				PtA.TangentLength = (PtA.Type == FZoneShapePointType::Bezier) ? H0Len : 0.0f;

				FZoneShapePoint PtB(Q3);
				PtB.Type = (H1Len > 0.1f) ? FZoneShapePointType::Bezier : FZoneShapePointType::Sharp;
				PtB.SetRotationFromForwardAndUp(TanB, UpB);
				PtB.TangentLength = (PtB.Type == FZoneShapePointType::Bezier) ? H1Len : 0.0f;

				Out.Points = { PtA, PtB };
				Out.AdjustedPoints = Out.Points;
				return Out;
			}

			// 多跨曲线：首尾使用精确端切点，中间按最大步长 ~300cm 加密 AutoBezier 点并在首尾锁定 Tangent
			const float SubLen = FMath::Max(1.0f, EndArcCm - StartArcCm);
			const int32 NumSegs = FMath::Clamp(FMath::CeilToInt(SubLen / 300.0f), 2, 32);

			Out.Points.Reserve(NumSegs + 1);
			for (int32 i = 0; i <= NumSegs; ++i)
			{
				const float Arc = FMath::Lerp(StartArcCm, EndArcCm, static_cast<float>(i) / static_cast<float>(NumSegs));
				FVector Pos, Tan, Up;
				EvalAtArcLength(Arc, Pos, Tan, Up);

				FZoneShapePoint Pt(Pos);
				Pt.Type = FZoneShapePointType::AutoBezier;
				Pt.SetRotationFromForwardAndUp(Tan, Up);
				Out.Points.Add(Pt);
			}

			// 中间点计算 AutoBezier 切线后，强制恢复首尾端点的精确切线朝向与合理柄长（防止首尾偏向）
			for (int32 i = 1; i < Out.Points.Num() - 1; ++i)
			{
				FZoneShapePoint::UpdateRotationAndTangent(Out.Points, i, false);
			}

			const float SegAvgLen = SubLen / static_cast<float>(NumSegs);
			{
				FVector PosA, TanA, UpA;
				EvalAtArcLength(StartArcCm, PosA, TanA, UpA);
				Out.Points[0].Position = PosA;
				Out.Points[0].Type = FZoneShapePointType::Bezier;
				Out.Points[0].SetRotationFromForwardAndUp(TanA, UpA);
				Out.Points[0].TangentLength = SegAvgLen / 3.0f;

				FVector PosB, TanB, UpB;
				EvalAtArcLength(EndArcCm, PosB, TanB, UpB);
				Out.Points.Last().Position = PosB;
				Out.Points.Last().Type = FZoneShapePointType::Bezier;
				Out.Points.Last().SetRotationFromForwardAndUp(TanB, UpB);
				Out.Points.Last().TangentLength = SegAvgLen / 3.0f;
			}

			Out.AdjustedPoints = Out.Points;
			return Out;
		}
	};

	struct FMatchedSplineEndpoint
	{
		int32 SplineSnapIdx = INDEX_NONE;
		bool bConnectedAtSplineEnd = false; // true = Spline 终点(Last)接路口边；false = Spline 起点(0)接路口边
		int32 IntersectionSnapIdx = INDEX_NONE;
		int32 EntryId = INDEX_NONE;
	};

	bool FindConnectedSplineForEdge(
		TConstArrayView<FZoneShapeSnapshot> Snapshots,
		const int32 IntersectionSnapIdx,
		const int32 EntryId,
		const float MatchToleranceCm,
		FMatchedSplineEndpoint& OutMatch)
	{
		if (!Snapshots.IsValidIndex(IntersectionSnapIdx))
		{
			return false;
		}
		const FZoneShapeSnapshot& PolySnap = Snapshots[IntersectionSnapIdx];
		const TArray<FZoneShapePoint>& PolyPoints = GetMatchPoints(PolySnap);
		if (PolySnap.ShapeType != FZoneShapeType::Polygon || !PolyPoints.IsValidIndex(EntryId)
			|| PolyPoints[EntryId].Type != FZoneShapePointType::LaneProfile)
		{
			return false;
		}

		const FVector EdgeWorld = PolySnap.Transform.TransformPosition(PolyPoints[EntryId].Position);
		const FVector EdgeForward = FVector(PolySnap.Transform.TransformVector(
			PolyPoints[EntryId].Rotation.RotateVector(FVector::ForwardVector))).GetSafeNormal();
		const float TolSq = FMath::Square(FMath::Max(0.1f, MatchToleranceCm));

		float BestScore = -MAX_flt;
		bool bFound = false;

		for (int32 SnapIdx = 0; SnapIdx < Snapshots.Num(); ++SnapIdx)
		{
			const FZoneShapeSnapshot& SplineSnap = Snapshots[SnapIdx];
			if (SplineSnap.ShapeType != FZoneShapeType::Spline)
			{
				continue;
			}
			const TArray<FZoneShapePoint>& SplinePoints = GetMatchPoints(SplineSnap);
			if (SplinePoints.Num() < 2)
			{
				continue;
			}

			for (const bool bTestEnd : { false, true })
			{
				const int32 PtIdx = bTestEnd ? (SplinePoints.Num() - 1) : 0;
				const FVector EndWorld = SplineSnap.Transform.TransformPosition(SplinePoints[PtIdx].Position);
				const float DistSq = FVector::DistSquared(EndWorld, EdgeWorld);
				if (DistSq > TolSq)
				{
					continue;
				}

				const FVector SplineTan = FVector(SplineSnap.Transform.TransformVector(
					SplinePoints[PtIdx].Rotation.RotateVector(FVector::ForwardVector))).GetSafeNormal();
				const float Alignment = FMath::Abs(FVector::DotProduct(EdgeForward, SplineTan));
				const float Score = Alignment * 100.0f - FMath::Sqrt(DistSq);

				if (!bFound || Score > BestScore)
				{
					bFound = true;
					BestScore = Score;
					OutMatch.SplineSnapIdx = SnapIdx;
					OutMatch.bConnectedAtSplineEnd = bTestEnd;
					OutMatch.IntersectionSnapIdx = IntersectionSnapIdx;
					OutMatch.EntryId = EntryId;
				}
			}
		}

		return bFound;
	}

	void FillTransitionSlotArray(const FZoneLaneProfile& EffectiveProfile, FZoneLaneSlotTypesArray& OutSlots)
	{
		OutSlots.LaneSlots.Reset();
		for (const FZoneLaneDesc& Lane : EffectiveProfile.Lanes)
		{
			if (Lane.Direction == EZoneLaneDirection::Forward)
			{
				FSlotInfor& Slot = OutSlots.LaneSlots.AddDefaulted_GetRef();
				// 显式启用规则并禁止 TurnAround，避免过渡段内部生成同端掉头车道；
				// 同时放宽 TurnThresholdAngle 至 85 度，保证横向偏移分合流一律按 Straight 放行、
				// 不触发 RightTurn 的 DestSlot.SlotIndex == 0 删槽规则。
				Slot.bIsConfigured = true;
				Slot.SetAllowedTurns(
					static_cast<int32>(EZoneLaneTurnFlags::Straight)
					| static_cast<int32>(EZoneLaneTurnFlags::LeftTurn)
					| static_cast<int32>(EZoneLaneTurnFlags::RightTurn));
				Slot.TangentScale = 1.0f;
				Slot.TurnThresholdAngle = 85.0f;
			}
		}
	}

	FZoneShapeSnapshot BuildTransitionPolygonSnapshot(
		const FSplineCurveEvaluator& Curve,
		const float StartArcCm,
		const float EndArcCm,
		const FZoneLaneProfile& StartForwardProfile,
		const FZoneLaneProfile& EndForwardProfile,
		const FZoneGraphTagMask BaseTags,
		const FZoneGraphTag TransitionTag,
		const FZoneGraphTag IntersectionTag,
		const int32 ZoneIndex)
	{
		FVector PosStart, TanStart, UpStart;
		FVector PosEnd, TanEnd, UpEnd;
		Curve.EvalAtArcLength(StartArcCm, PosStart, TanStart, UpStart);
		Curve.EvalAtArcLength(EndArcCm, PosEnd, TanEnd, UpEnd);

		FZoneShapePoint Pt0(PosStart);
		Pt0.Type = FZoneShapePointType::LaneProfile;
		Pt0.SetRotationFromForwardAndUp(TanStart, UpStart);
		Pt0.TangentLength = StartForwardProfile.GetLanesTotalWidth() * 0.5f;

		FZoneShapePoint Pt1(PosEnd);
		Pt1.Type = FZoneShapePointType::LaneProfile;
		Pt1.SetRotationFromForwardAndUp(-TanEnd, UpEnd);
		Pt1.TangentLength = EndForwardProfile.GetLanesTotalWidth() * 0.5f;

		const FZoneLaneProfile Pt1Profile = MakeReversedProfile(EndForwardProfile);

		FZoneShapeSnapshot Trans;
		Trans.ShapeType = FZoneShapeType::Polygon;
		Trans.PolygonRoutingType = EZoneShapePolygonRoutingType::Bezier;
		Trans.Points = { Pt0, Pt1 };
		Trans.AdjustedPoints = Trans.Points;
		Trans.LaneProfiles = { StartForwardProfile, Pt1Profile };
		Trans.bReverseLaneProfile = false;
		Trans.Transform = FTransform::Identity;
		Trans.ZoneIndex = ZoneIndex;

		Trans.Tags = BaseTags;
		if (IntersectionTag.IsValid())
		{
			Trans.Tags.Remove(IntersectionTag);
		}
		if (TransitionTag.IsValid())
		{
			Trans.Tags.Add(TransitionTag);
		}

		Trans.SlotTypes.SetNum(2);
		FillTransitionSlotArray(StartForwardProfile, Trans.SlotTypes[0]);
		FillTransitionSlotArray(Pt1Profile, Trans.SlotTypes[1]);
		return Trans;
	}

	struct FPreparedEdgeCut
	{
		const FRoadEdgeChannelizationOverride* Override = nullptr;
		int32 IntersectionSnapIdx = INDEX_NONE;
		bool bAtSplineEnd = false;
		float ApproachLenCm = 0.0f;
		float TransitionLenCm = 0.0f;
	};
}

FZoneGraphTag FRoadChannelizationSplitter::FindTagByName(const FName TagName)
{
	if (TagName.IsNone())
	{
		return FZoneGraphTag::None;
	}
	if (const UZoneGraphSettings* Settings = GetDefault<UZoneGraphSettings>())
	{
		for (const FZoneGraphTagInfo& Info : Settings->GetTagInfos())
		{
			if (Info.IsValid() && Info.Name == TagName)
			{
				return Info.Tag;
			}
		}
	}
	return FZoneGraphTag::None;
}

bool FRoadChannelizationSplitter::AreLaneProfilesEffectivelyEqual(
	const FZoneLaneProfile& A,
	const FZoneLaneProfile& B,
	const float WidthToleranceCm)
{
	if (A.Lanes.Num() != B.Lanes.Num())
	{
		return false;
	}
	for (int32 i = 0; i < A.Lanes.Num(); ++i)
	{
		const FZoneLaneDesc& LaneA = A.Lanes[i];
		const FZoneLaneDesc& LaneB = B.Lanes[i];
		if (LaneA.Direction != LaneB.Direction
			|| LaneA.Tags != LaneB.Tags
			|| !FMath::IsNearlyEqual(LaneA.Width, LaneB.Width, WidthToleranceCm))
		{
			return false;
		}
	}
	return true;
}

bool FRoadChannelizationSplitter::IsProfileCompatibleWithFixedRoad(
	const FZoneLaneProfile& FixedEdgeViewProfile,
	const FZoneLaneProfile& CandidateEdgeViewProfile,
	const float TotalWidthToleranceCm,
	FString* OutReason)
{
	auto Fail = [OutReason](const TCHAR* Msg)
	{
		if (OutReason != nullptr)
		{
			*OutReason = Msg;
		}
		return false;
	};

	if (FixedEdgeViewProfile.Lanes.IsEmpty() || CandidateEdgeViewProfile.Lanes.IsEmpty())
	{
		return Fail(TEXT("Lane profile must contain at least one lane."));
	}

	auto ValidateWidths = [](const FZoneLaneProfile& Profile)
	{
		for (const FZoneLaneDesc& Lane : Profile.Lanes)
		{
			if (!FMath::IsFinite(Lane.Width) || Lane.Width <= 0.0f)
			{
				return false;
			}
		}
		return true;
	};
	if (!ValidateWidths(FixedEdgeViewProfile) || !ValidateWidths(CandidateEdgeViewProfile))
	{
		return Fail(TEXT("Lane width must be positive and finite."));
	}

	const float FixedWidth = FixedEdgeViewProfile.GetLanesTotalWidth();
	const float CandWidth = CandidateEdgeViewProfile.GetLanesTotalWidth();
	if (!FMath::IsNearlyEqual(FixedWidth, CandWidth, TotalWidthToleranceCm))
	{
		return Fail(TEXT("Candidate profile total width does not match the fixed road width."));
	}

	auto CountTrafficLanes = [](const FZoneLaneProfile& Profile)
	{
		int32 Count = 0;
		for (const FZoneLaneDesc& Lane : Profile.Lanes)
		{
			if (Lane.Direction != EZoneLaneDirection::None)
			{
				++Count;
			}
		}
		return Count;
	};
	if (CountTrafficLanes(FixedEdgeViewProfile) != CountTrafficLanes(CandidateEdgeViewProfile))
	{
		return Fail(TEXT("Candidate profile total lane count does not match the fixed road lane count."));
	}

	auto CheckDirectionCompatibility = [&Fail](
		const FZoneLaneProfile& Fixed,
		const FZoneLaneProfile& Cand,
		const EZoneLaneDirection Dir,
		const TCHAR* DirLabel)
	{
		TArray<const FZoneLaneDesc*> FixedLanes;
		TArray<const FZoneLaneDesc*> CandLanes;
		for (const FZoneLaneDesc& Lane : Fixed.Lanes)
		{
			if (Lane.Direction == Dir)
			{
				FixedLanes.Add(&Lane);
			}
		}
		for (const FZoneLaneDesc& Lane : Cand.Lanes)
		{
			if (Lane.Direction == Dir)
			{
				CandLanes.Add(&Lane);
			}
		}

		if (FixedLanes.IsEmpty() != CandLanes.IsEmpty())
		{
			const FString Msg = FixedLanes.IsEmpty()
				? FString::Printf(TEXT("Fixed road has no %s lanes; candidate cannot introduce dead-end %s lanes."), DirLabel, DirLabel)
				: FString::Printf(TEXT("Fixed road requires at least one %s lane to avoid blocking connected traffic."), DirLabel);
			return Fail(*Msg);
		}

		for (const FZoneLaneDesc* FLane : FixedLanes)
		{
			const bool bAnyMatch = CandLanes.ContainsByPredicate([FLane](const FZoneLaneDesc* CLane)
			{
				return FLane->Tags.ContainsAny(CLane->Tags);
			});
			if (!bAnyMatch)
			{
				return Fail(TEXT("A fixed road lane has no compatible tag match in the candidate profile."));
			}
		}
		for (const FZoneLaneDesc* CLane : CandLanes)
		{
			const bool bAnyMatch = FixedLanes.ContainsByPredicate([CLane](const FZoneLaneDesc* FLane)
			{
				return CLane->Tags.ContainsAny(FLane->Tags);
			});
			if (!bAnyMatch)
			{
				return Fail(TEXT("A candidate lane has no compatible tag match in the fixed road profile."));
			}
		}

		return true;
	};

	if (!CheckDirectionCompatibility(FixedEdgeViewProfile, CandidateEdgeViewProfile, EZoneLaneDirection::Forward, TEXT("incoming")))
	{
		return false;
	}
	if (!CheckDirectionCompatibility(FixedEdgeViewProfile, CandidateEdgeViewProfile, EZoneLaneDirection::Backward, TEXT("outgoing")))
	{
		return false;
	}

	if (OutReason != nullptr)
	{
		OutReason->Reset();
	}
	return true;
}

bool FRoadChannelizationSplitter::QueryAvailableChannelizationProfiles(
	TConstArrayView<FZoneShapeSnapshot> BaseSnapshots,
	const int32 IntersectionZoneIndex,
	const int32 EntryId,
	TConstArrayView<FZoneLaneProfile> AllProfiles,
	TArray<FZoneLaneProfile>& OutCompatibleProfiles,
	const FRoadChannelizationConfig& Config)
{
	OutCompatibleProfiles.Reset();

	const int32 IntersectSnapIdx = ResolveSnapshotIndexByZone(BaseSnapshots, IntersectionZoneIndex);
	if (IntersectSnapIdx == INDEX_NONE)
	{
		return false;
	}

	FMatchedSplineEndpoint Match;
	if (!FindConnectedSplineForEdge(BaseSnapshots, IntersectSnapIdx, EntryId, Config.EndpointMatchToleranceCm, Match))
	{
		return false;
	}

	const FZoneLaneProfile SplineEff = ResolveSplineEffectiveProfile(BaseSnapshots[Match.SplineSnapIdx]);
	const FZoneLaneProfile FixedEdgeView = Match.bConnectedAtSplineEnd ? SplineEff : MakeReversedProfile(SplineEff);

	for (const FZoneLaneProfile& Candidate : AllProfiles)
	{
		if (IsProfileCompatibleWithFixedRoad(FixedEdgeView, Candidate, Config.TotalWidthToleranceCm, nullptr))
		{
			OutCompatibleProfiles.Add(Candidate);
		}
	}

	return true;
}

bool FRoadChannelizationSplitter::CompileSnapshotsWithChannelization(
	TConstArrayView<FZoneShapeSnapshot> BaseSnapshots,
	TConstArrayView<FRoadEdgeChannelizationOverride> Overrides,
	TArray<FZoneShapeSnapshot>& OutCompiledSnapshots,
	FString& OutError,
	const FRoadChannelizationConfig& Config)
{
	OutError.Reset();
	OutCompiledSnapshots.Reset();

	if (BaseSnapshots.IsEmpty())
	{
		OutError = TEXT("Base snapshots are empty.");
		return false;
	}

	OutCompiledSnapshots.Append(BaseSnapshots.GetData(), BaseSnapshots.Num());
	for (int32 i = 0; i < OutCompiledSnapshots.Num(); ++i)
	{
		if (OutCompiledSnapshots[i].ZoneIndex == INDEX_NONE)
		{
			OutCompiledSnapshots[i].ZoneIndex = i;
		}
	}

	if (Overrides.IsEmpty())
	{
		return true;
	}

	const FZoneGraphTag TransitionTag = FindTagByName(Config.TransitionTagName);
	const FZoneGraphTag IntersectionTag = FindTagByName(Config.IntersectionTagName);

	// 将所有有效覆写归组到对应的基础 Spline
	TMap<int32, TArray<FPreparedEdgeCut>> CutsPerSpline;
	TSet<TPair<int32, int32>> SeenEdges;

	for (const FRoadEdgeChannelizationOverride& Override : Overrides)
	{
		const TPair<int32, int32> EdgeKey(Override.IntersectionZoneIndex, Override.EntryId);
		if (SeenEdges.Contains(EdgeKey))
		{
			OutError = FString::Printf(TEXT("Duplicate channelization override for intersection %d entry %d."),
				Override.IntersectionZoneIndex, Override.EntryId);
			return false;
		}
		SeenEdges.Add(EdgeKey);

		const int32 IntersectSnapIdx = ResolveSnapshotIndexByZone(BaseSnapshots, Override.IntersectionZoneIndex);
		if (IntersectSnapIdx == INDEX_NONE)
		{
			OutError = FString::Printf(TEXT("Cannot find intersection snapshot for zone %d."), Override.IntersectionZoneIndex);
			return false;
		}

		FMatchedSplineEndpoint Match;
		if (!FindConnectedSplineForEdge(BaseSnapshots, IntersectSnapIdx, Override.EntryId, Config.EndpointMatchToleranceCm, Match))
		{
			OutError = FString::Printf(TEXT("Intersection %d entry %d is not connected to a road spline."),
				Override.IntersectionZoneIndex, Override.EntryId);
			return false;
		}

		const FZoneLaneProfile SplineEff = ResolveSplineEffectiveProfile(BaseSnapshots[Match.SplineSnapIdx]);
		const FZoneLaneProfile FixedEdgeView = Match.bConnectedAtSplineEnd ? SplineEff : MakeReversedProfile(SplineEff);

		FString CompatError;
		if (!IsProfileCompatibleWithFixedRoad(FixedEdgeView, Override.TargetEffectiveProfile, Config.TotalWidthToleranceCm, &CompatError))
		{
			OutError = FString::Printf(TEXT("Intersection %d entry %d: %s"),
				Override.IntersectionZoneIndex, Override.EntryId, *CompatError);
			return false;
		}

		// 若蓝框目标配比与红框完全一致，视作无需切分（只确保路口边对齐红框即可）
		if (AreLaneProfilesEffectivelyEqual(FixedEdgeView, Override.TargetEffectiveProfile))
		{
			continue;
		}

		FPreparedEdgeCut Cut;
		Cut.Override = &Override;
		Cut.IntersectionSnapIdx = IntersectSnapIdx;
		Cut.bAtSplineEnd = Match.bConnectedAtSplineEnd;
		CutsPerSpline.FindOrAdd(Match.SplineSnapIdx).Add(Cut);
	}

	// 逐条需要拆分的 Spline 计算长度、切分出红框段 + 过渡 Polygon + 蓝框段
	for (auto& Pair : CutsPerSpline)
	{
		const int32 SplineIdx = Pair.Key;
		TArray<FPreparedEdgeCut>& Cuts = Pair.Value;
		if (Cuts.IsEmpty())
		{
			continue;
		}

		if (Cuts.Num() > 2 || (Cuts.Num() == 2 && Cuts[0].bAtSplineEnd == Cuts[1].bAtSplineEnd))
		{
			OutError = FString::Printf(TEXT("Spline snapshot %d received conflicting overrides at the same endpoint."), SplineIdx);
			return false;
		}

		const FZoneShapeSnapshot& BaseSpline = BaseSnapshots[SplineIdx];
		FSplineCurveEvaluator Curve;
		if (!Curve.BuildFromSnapshot(BaseSpline))
		{
			OutError = FString::Printf(TEXT("Spline snapshot %d has degenerate geometry."), SplineIdx);
			return false;
		}

		// 首版固定长度 + 极短道路比例压缩兜底
		const float DesiredPerEnd = Config.ApproachLengthCm + Config.TransitionLengthCm;
		const float MinPerEnd = Config.MinShortRoadApproachLengthCm + Config.MinShortRoadTransitionLengthCm;
		const float TotalRequiredDefault = DesiredPerEnd * static_cast<float>(Cuts.Num()) + Config.MinFixedTrunkLengthCm;
		const float TotalRequiredMin = MinPerEnd * static_cast<float>(Cuts.Num()) + Config.MinFixedTrunkLengthCm;

		if (Curve.TotalLengthCm < TotalRequiredMin)
		{
			OutError = FString::Printf(
				TEXT("Road spline %d is too short (%.1fcm < minimum %.1fcm) for channelization."),
				SplineIdx, Curve.TotalLengthCm, TotalRequiredMin);
			return false;
		}

		float EffectiveApproachCm = Config.ApproachLengthCm;
		float EffectiveTransitionCm = Config.TransitionLengthCm;
		if (Curve.TotalLengthCm < TotalRequiredDefault)
		{
			const float AvailablePerEnd = (Curve.TotalLengthCm - Config.MinFixedTrunkLengthCm) / static_cast<float>(Cuts.Num());
			const float Ratio = FMath::Clamp(AvailablePerEnd / FMath::Max(1.0f, DesiredPerEnd), 0.0f, 1.0f);
			EffectiveApproachCm = FMath::Max(Config.MinShortRoadApproachLengthCm, Config.ApproachLengthCm * Ratio);
			EffectiveTransitionCm = FMath::Max(Config.MinShortRoadTransitionLengthCm, Config.TransitionLengthCm * Ratio);
		}

		const FZoneLaneProfile BaseSplineEff = ResolveSplineEffectiveProfile(BaseSpline);

		float TrunkStartArc = 0.0f;
		float TrunkEndArc = Curve.TotalLengthCm;

		const FPreparedEdgeCut* StartCut = nullptr;
		const FPreparedEdgeCut* EndCut = nullptr;
		for (const FPreparedEdgeCut& Cut : Cuts)
		{
			if (Cut.bAtSplineEnd)
			{
				EndCut = &Cut;
			}
			else
			{
				StartCut = &Cut;
			}
		}

		if (StartCut != nullptr)
		{
			TrunkStartArc = EffectiveApproachCm + EffectiveTransitionCm;
		}
		if (EndCut != nullptr)
		{
			TrunkEndArc = Curve.TotalLengthCm - (EffectiveApproachCm + EffectiveTransitionCm);
		}

		if (TrunkEndArc - TrunkStartArc < Config.MinFixedTrunkLengthCm - 1.0f)
		{
			OutError = FString::Printf(TEXT("Road spline %d fixed trunk segment is below minimum length."), SplineIdx);
			return false;
		}

		// 1) 原 Spline 位置保留给红框段，保证其余未改动的 ZoneIndex 全部稳定不变
		OutCompiledSnapshots[SplineIdx] = Curve.ExtractSubSplineSnapshot(
			TrunkStartArc, TrunkEndArc, BaseSplineEff, BaseSpline.Tags, BaseSpline.ZoneIndex);

		// 2) 若起点端（0）有覆写：[0, Approach] = 蓝框，[Approach, Approach+Transition] = 过渡 Polygon
		if (StartCut != nullptr)
		{
			const FZoneLaneProfile BlueSplineForwardProfile = MakeReversedProfile(StartCut->Override->TargetEffectiveProfile);

			const int32 TransZoneIndex = OutCompiledSnapshots.Num();
			FZoneShapeSnapshot TransPoly = BuildTransitionPolygonSnapshot(
				Curve,
				EffectiveApproachCm,
				TrunkStartArc,
				BlueSplineForwardProfile,
				BaseSplineEff,
				BaseSpline.Tags,
				TransitionTag,
				IntersectionTag,
				TransZoneIndex);
			OutCompiledSnapshots.Add(MoveTemp(TransPoly));

			const int32 BlueZoneIndex = OutCompiledSnapshots.Num();
			FZoneShapeSnapshot BlueSpline = Curve.ExtractSubSplineSnapshot(
				0.0f, EffectiveApproachCm, BlueSplineForwardProfile, BaseSpline.Tags, BlueZoneIndex);
			OutCompiledSnapshots.Add(MoveTemp(BlueSpline));

			// 更新对应路口边快照的 Profile，保留有效范围槽位约束
			FZoneShapeSnapshot& IntersectSnap = OutCompiledSnapshots[StartCut->IntersectionSnapIdx];
			const int32 EntryId = StartCut->Override->EntryId;
			const FZoneLaneProfile StoredProfile = ConvertEdgeViewToStoredProfile(
				IntersectSnap, EntryId, StartCut->Override->TargetEffectiveProfile);
			if (!IntersectSnap.SetLaneProfileForEntry(EntryId, StoredProfile))
			{
				OutError = FString::Printf(TEXT("Failed to update intersection %d entry %d profile."),
					StartCut->Override->IntersectionZoneIndex, EntryId);
				return false;
			}
		}

		// 3) 若终点端（Last）有覆写：[TrunkEnd, TrunkEnd+Transition] = 过渡 Polygon，[TrunkEnd+Transition, Total] = 蓝框
		if (EndCut != nullptr)
		{
			const float BlueStartArc = TrunkEndArc + EffectiveTransitionCm;
			const FZoneLaneProfile& BlueSplineForwardProfile = EndCut->Override->TargetEffectiveProfile;

			const int32 TransZoneIndex = OutCompiledSnapshots.Num();
			FZoneShapeSnapshot TransPoly = BuildTransitionPolygonSnapshot(
				Curve,
				TrunkEndArc,
				BlueStartArc,
				BaseSplineEff,
				BlueSplineForwardProfile,
				BaseSpline.Tags,
				TransitionTag,
				IntersectionTag,
				TransZoneIndex);
			OutCompiledSnapshots.Add(MoveTemp(TransPoly));

			const int32 BlueZoneIndex = OutCompiledSnapshots.Num();
			FZoneShapeSnapshot BlueSpline = Curve.ExtractSubSplineSnapshot(
				BlueStartArc, Curve.TotalLengthCm, BlueSplineForwardProfile, BaseSpline.Tags, BlueZoneIndex);
			OutCompiledSnapshots.Add(MoveTemp(BlueSpline));

			FZoneShapeSnapshot& IntersectSnap = OutCompiledSnapshots[EndCut->IntersectionSnapIdx];
			const int32 EntryId = EndCut->Override->EntryId;
			const FZoneLaneProfile StoredProfile = ConvertEdgeViewToStoredProfile(
				IntersectSnap, EntryId, EndCut->Override->TargetEffectiveProfile);
			if (!IntersectSnap.SetLaneProfileForEntry(EntryId, StoredProfile))
			{
				OutError = FString::Printf(TEXT("Failed to update intersection %d entry %d profile."),
					EndCut->Override->IntersectionZoneIndex, EntryId);
				return false;
			}
		}
	}

	return true;
}
