// Copyright Epic Games, Inc. All Rights Reserved.

#include "ZoneGraphTypes.h"
#include "Algo/Reverse.h"
#include "Serialization/CustomVersion.h"

namespace
{
	const FGuid ZoneLaneTurnMaskVersionGuid(0xE2E60641, 0xD17A4A43, 0x9FE6B2B7, 0x0F85C2D1);
	constexpr int32 ZoneLaneTurnMaskVersion = 1;
	constexpr int32 StraightTurn = static_cast<int32>(EZoneLaneTurnFlags::Straight);
	constexpr int32 LeftTurn = static_cast<int32>(EZoneLaneTurnFlags::LeftTurn);
	constexpr int32 RightTurn = static_cast<int32>(EZoneLaneTurnFlags::RightTurn);
	constexpr int32 TurnAround = static_cast<int32>(EZoneLaneTurnFlags::TurnAround);
	FCustomVersionRegistration RegisterZoneLaneTurnMaskVersion(ZoneLaneTurnMaskVersionGuid, ZoneLaneTurnMaskVersion, TEXT("ZoneLaneTurnMask"));
}

DEFINE_LOG_CATEGORY(LogZoneGraph);

const FZoneHandle FZoneHandle::Invalid = FZoneHandle();
const uint8 FZoneShapePoint::InheritLaneProfile = 0xff;
const uint16 FZoneGraphDataHandle::InvalidGeneration = 0;
const uint8 FZoneGraphTag::NoneValue = 0xff;
const FZoneGraphTag FZoneGraphTag::None = FZoneGraphTag();
const FZoneGraphTagMask FZoneGraphTagMask::All = FZoneGraphTagMask(0xffffffff);
const FZoneGraphTagMask FZoneGraphTagMask::None = FZoneGraphTagMask(0);

bool FSlotInfor::IsValidTurnMask(const int32 TurnMask)
{
	return (TurnMask & ~AllTurnMask) == 0;
}

FZoneLaneSlotType FSlotInfor::GetPresetTypeForMask(const int32 TurnMask)
{
	switch (TurnMask)
	{
	case StraightTurn: return FZoneLaneSlotType::Straight;
	case LeftTurn: return FZoneLaneSlotType::LeftTurn;
	case RightTurn: return FZoneLaneSlotType::RightTurn;
	case StraightTurn | RightTurn: return FZoneLaneSlotType::StraightRight;
	case StraightTurn | LeftTurn: return FZoneLaneSlotType::StraightLeft;
	case LeftTurn | RightTurn: return FZoneLaneSlotType::LeftRight;
	case StraightTurn | LeftTurn | RightTurn: return FZoneLaneSlotType::StrLeftRight;
	case TurnAround: return FZoneLaneSlotType::TurnAround;
	case LeftTurn | TurnAround: return FZoneLaneSlotType::LeftTurnAround;
	case AllTurnMask: return FZoneLaneSlotType::StrLeftRightRound;
	default: return FZoneLaneSlotType::UseTurnMask;
	}
}

bool FSlotInfor::SetPresetType(const FZoneLaneSlotType NewType)
{
	int32 TurnMask = 0;
	switch (NewType)
	{
	case FZoneLaneSlotType::Straight: TurnMask = StraightTurn; break;
	case FZoneLaneSlotType::LeftTurn: TurnMask = LeftTurn; break;
	case FZoneLaneSlotType::RightTurn: TurnMask = RightTurn; break;
	case FZoneLaneSlotType::StraightRight: TurnMask = StraightTurn | RightTurn; break;
	case FZoneLaneSlotType::StraightLeft: TurnMask = StraightTurn | LeftTurn; break;
	case FZoneLaneSlotType::LeftRight: TurnMask = LeftTurn | RightTurn; break;
	case FZoneLaneSlotType::StrLeftRight: TurnMask = StraightTurn | LeftTurn | RightTurn; break;
	case FZoneLaneSlotType::TurnAround: TurnMask = TurnAround; break;
	case FZoneLaneSlotType::LeftTurnAround: TurnMask = LeftTurn | TurnAround; break;
	case FZoneLaneSlotType::StrLeftRightRound: TurnMask = AllTurnMask; break;
	case FZoneLaneSlotType::Custom:
		Type = NewType;
		bUseCustomDestination = true;
		bIsConfigured = true;
		return true;
	default:
		return false;
	}

	Type = NewType;
	AllowedTurns = TurnMask;
	bUseCustomDestination = false;
	bIsConfigured = true;
	return true;
}

bool FSlotInfor::SetAllowedTurns(const int32 TurnMask)
{
	if (!IsValidTurnMask(TurnMask))
	{
		return false;
	}

	AllowedTurns = TurnMask;
	bUseCustomDestination = false;
	Type = GetPresetTypeForMask(TurnMask);
	bIsConfigured = true;
	return true;
}

FZoneLaneSlotType FSlotInfor::GetPresetType() const
{
	return bUseCustomDestination ? FZoneLaneSlotType::Custom : GetPresetTypeForMask(AllowedTurns);
}

bool FSlotInfor::Serialize(FArchive& Ar)
{
	Ar.UsingCustomVersion(ZoneLaneTurnMaskVersionGuid);
	return false;
}

void FSlotInfor::PostSerialize(const FArchive& Ar)
{
	if (bIsConfigured && Ar.IsLoading() && Ar.IsPersistent() && !Ar.IsTransacting()
		&& Ar.CustomVer(ZoneLaneTurnMaskVersionGuid) < ZoneLaneTurnMaskVersion)
	{
		const FZoneLaneSlotType LegacyType = Type == FZoneLaneSlotType::StrLeftRight
			? FZoneLaneSlotType::StrLeftRightRound : Type;
		if (!SetPresetType(LegacyType))
		{
			UE_LOG(LogZoneGraph, Warning, TEXT("Invalid legacy lane slot type %d; no turns are enabled."), static_cast<int32>(Type));
			SetAllowedTurns(0);
		}
	}
}

bool FZoneLaneDesc::operator==(const FZoneLaneDesc& Other) const
{
	return Width == Other.Width && Direction == Other.Direction && Tags == Other.Tags;
}

void FZoneShapePoint::UpdateRotationAndTangent(TArray<FZoneShapePoint>& ShapePoints, const int32 PointIndex, const bool bClosed)
{
	const int32 NumPoints = ShapePoints.Num();
	if (!ShapePoints.IsValidIndex(PointIndex))
	{
		return;
	}
	FZoneShapePoint& Point = ShapePoints[PointIndex];
	if (NumPoints < 2)
	{
		Point.Rotation = FRotator::ZeroRotator;
		Point.TangentLength = 0.0f;
		return;
	}

	const int32 PrevPointIndex = bClosed ? (PointIndex + NumPoints - 1) % NumPoints : PointIndex - 1;
	const int32 NextPointIndex = bClosed ? (PointIndex + 1) % NumPoints : PointIndex + 1;
	const bool bAllowAutoBezier = Point.Type == FZoneShapePointType::Sharp;
	FVector PrevPosition = Point.Position;
	if (PrevPointIndex >= 0)
	{
		const FZoneShapePoint& PrevPoint = ShapePoints[PrevPointIndex];
		if (PrevPoint.Type == FZoneShapePointType::Bezier || (bAllowAutoBezier && PrevPoint.Type == FZoneShapePointType::AutoBezier))
		{
			PrevPosition = PrevPoint.GetOutControlPoint();
		}
		else if (PrevPoint.Type == FZoneShapePointType::LaneProfile)
		{
			PrevPosition = PrevPoint.GetLaneProfileRight();
		}
		else
		{
			PrevPosition = PrevPoint.Position;
		}
	}

	FVector NextPosition = Point.Position;
	if (NextPointIndex < NumPoints)
	{
		const FZoneShapePoint& NextPoint = ShapePoints[NextPointIndex];
		if (NextPoint.Type == FZoneShapePointType::Bezier || (bAllowAutoBezier && NextPoint.Type == FZoneShapePointType::AutoBezier))
		{
			NextPosition = NextPoint.GetInControlPoint();
		}
		else if (NextPoint.Type == FZoneShapePointType::LaneProfile)
		{
			NextPosition = NextPoint.GetLaneProfileLeft();
		}
		else
		{
			NextPosition = NextPoint.Position;
		}
	}

	const FVector Tangent = (NextPosition - PrevPosition) * 0.5f / 3.0f;
	const FRotator NewRotation = Tangent.Rotation();
	Point.Rotation.Pitch = NewRotation.Pitch;
	Point.Rotation.Yaw = NewRotation.Yaw;
	Point.TangentLength = Point.Type == FZoneShapePointType::AutoBezier || Point.Type == FZoneShapePointType::Bezier
		? Tangent.Size() : 0.0f;
}

FVector FZoneShapePoint::GetInControlPoint() const
{
	return Position + Rotation.RotateVector(FVector::BackwardVector) * TangentLength;
}


FVector FZoneShapePoint::GetOutControlPoint() const
{
	return Position + Rotation.RotateVector(FVector::ForwardVector) * TangentLength;
}

void FZoneShapePoint::SetInControlPoint(const FVector& InPoint)
{
	const FVector Tangent = Position - InPoint;
	const FRotator NewRotation = Tangent.Rotation();
	Rotation.Pitch = NewRotation.Pitch;
	Rotation.Yaw = NewRotation.Yaw;
	TangentLength = Tangent.Size();
}

void FZoneShapePoint::SetOutControlPoint(const FVector& InPoint)
{
	const FVector Tangent = InPoint - Position;
	const FRotator NewRotation = Tangent.Rotation();
	Rotation.Pitch = NewRotation.Pitch;
	Rotation.Yaw = NewRotation.Yaw;
	TangentLength = Tangent.Size();
}

FVector FZoneShapePoint::GetLaneProfileLeft() const
{
	return Position + Rotation.RotateVector(FVector::LeftVector) * TangentLength;
}

FVector FZoneShapePoint::GetLaneProfileRight() const
{
	return Position + Rotation.RotateVector(FVector::RightVector) * TangentLength;
}

void FZoneShapePoint::SetLaneProfileLeft(const FVector& InPoint)
{
	const FVector Tangent = Position - InPoint;
	const FRotator NewRotation = Tangent.Rotation();
	Rotation.Pitch = NewRotation.Pitch;
	Rotation.Yaw = NewRotation.Yaw + 90.0f; // For Lane Profile points, the rotation points into the shape.
	TangentLength = Tangent.Size();
}

void FZoneShapePoint::SetLaneProfileRight(const FVector& InPoint)
{
	const FVector Tangent = InPoint - Position;
	const FRotator NewRotation = Tangent.Rotation();
	Rotation.Pitch = NewRotation.Pitch;
	Rotation.Yaw = NewRotation.Yaw + 90.0f;	// For Lane Profile points, the rotation points into the shape.
	TangentLength = Tangent.Size();
}

void FZoneShapePoint::SetRotationFromForwardAndUp(const FVector& Forward, const FVector& Up)
{
	// This creates Look-at rotation towards the Forward direction using pitch/Yaw.
	Rotation = Forward.Rotation();

	// Figure out Roll from Up vector and current rotation.
	const FVector LocalUp = Rotation.Quaternion().UnrotateVector(Up);
	Rotation.Roll = FMath::RadiansToDegrees(FMath::Atan2(LocalUp.Y, LocalUp.Z));
}


void FZoneGraphStorage::Reset()
{
	Zones.Reset();
	Lanes.Reset();
	BoundaryPoints.Reset();
	LanePoints.Reset();
	LaneUpVectors.Reset();
	LaneTangentVectors.Reset();
	LanePointProgressions.Reset();
	LaneLinks.Reset();
	Bounds.Init();
}

bool FZoneLaneProfile::IsSymmetrical() const
{
	const int32 NumLanes = Lanes.Num();
	int32 First = 0;
	int32 Last = NumLanes - 1;
	bool bIsSymmetrical = true;
	while (First < Last)
	{
		const FZoneLaneDesc& FirstLane = Lanes[First];
		const FZoneLaneDesc& LastLane = Lanes[Last];

		// Check if the lanes are compatible when reversed.
		const bool bAreReverseCompatible = FMath::IsNearlyEqual(FirstLane.Width, LastLane.Width)
			&& FirstLane.Tags == LastLane.Tags
			&& FirstLane.Direction != LastLane.Direction;

		if (!bAreReverseCompatible)
		{
			bIsSymmetrical = false;
			break;
		}
		First++;
		Last--;
	}
	return bIsSymmetrical;
}

void FZoneLaneProfile::ReverseLanes()
{
	Algo::Reverse(Lanes);
	for (FZoneLaneDesc& Lane : Lanes)
	{
		if(Lane.Direction == EZoneLaneDirection::None)
		{
			continue;
		}
		Lane.Direction = Lane.Direction == EZoneLaneDirection::Forward ? EZoneLaneDirection::Backward : EZoneLaneDirection::Forward;
	}
}

FZoneLaneProfile FZoneShapeSnapshot::GetEffectiveLaneProfile(const int32 EntryId) const
{
	if (!LaneProfiles.IsValidIndex(EntryId) || !Points.IsValidIndex(EntryId))
	{
		return FZoneLaneProfile();
	}

	FZoneLaneProfile Profile = LaneProfiles[EntryId];

	// 反向标记的口径与烘焙一致（对照 ZoneGraphBuilder.cpp:427-439）：
	// 点级标记优先，点未指定自定义 profile 时再叠加 shape 级标记。
	const FZoneShapePoint& Point = Points[EntryId];
	bool bReverse = Point.bReverseLaneProfile;
	if (Point.LaneProfile == FZoneShapePoint::InheritLaneProfile && bReverseLaneProfile)
	{
		bReverse = !bReverse;
	}
	if (bReverse)
	{
		Profile.ReverseLanes();
	}

	return Profile;
}

bool FZoneShapeSnapshot::SetLaneProfileForEntry(const int32 EntryId, const FZoneLaneProfile& Profile)
{
	for (const FZoneLaneDesc& Lane : Profile.Lanes)
	{
		if (!FMath::IsFinite(Lane.Width) || Lane.Width <= 0.0f)
		{
			return false;
		}
	}

	if (ShapeType == FZoneShapeType::Spline)
	{
		if (EntryId != 0 || LaneProfiles.Num() != 1)
		{
			return false;
		}
		LaneProfiles[0] = Profile;
		return true;
	}

	if (ShapeType != FZoneShapeType::Polygon || Points.Num() != AdjustedPoints.Num() || !Points.IsValidIndex(EntryId)
		|| !AdjustedPoints.IsValidIndex(EntryId) || !LaneProfiles.IsValidIndex(EntryId)
		|| SlotTypes.IsEmpty() || Points[EntryId].Type != FZoneShapePointType::LaneProfile
		|| AdjustedPoints[EntryId].Type != FZoneShapePointType::LaneProfile)
	{
		return false;
	}

	LaneProfiles[EntryId] = Profile;
	const float HalfWidth = Profile.GetLanesTotalWidth() * 0.5f;
	Points[EntryId].TangentLength = HalfWidth;
	AdjustedPoints[EntryId].TangentLength = HalfWidth;
	for (const FZoneShapePointType PointType : { FZoneShapePointType::AutoBezier, FZoneShapePointType::Sharp })
	{
		for (int32 PointIndex = 0; PointIndex < Points.Num(); ++PointIndex)
		{
			if (Points[PointIndex].Type == PointType)
			{
				FZoneShapePoint::UpdateRotationAndTangent(Points, PointIndex, true);
				AdjustedPoints[PointIndex].Rotation = Points[PointIndex].Rotation;
				AdjustedPoints[PointIndex].TangentLength = Points[PointIndex].TangentLength;
			}
		}
	}

	return true;
}

static FSlotInfor* GetEditableSlotForEntry(FZoneShapeSnapshot& Snapshot, const int32 EntryId, const int32 SlotIndex)
{
	if (Snapshot.ShapeType != FZoneShapeType::Polygon || !Snapshot.Points.IsValidIndex(EntryId)
		|| Snapshot.Points[EntryId].Type != FZoneShapePointType::LaneProfile || !Snapshot.LaneProfiles.IsValidIndex(EntryId)
		|| Snapshot.SlotTypes.IsEmpty() || SlotIndex < 0)
	{
		return nullptr;
	}

	int32 ForwardLaneCount = 0;
	for (const FZoneLaneDesc& Lane : Snapshot.GetEffectiveLaneProfile(EntryId).Lanes)
	{
		ForwardLaneCount += Lane.Direction == EZoneLaneDirection::Forward ? 1 : 0;
	}
	if (SlotIndex >= ForwardLaneCount)
	{
		return nullptr;
	}

	if (!Snapshot.SlotTypes.IsValidIndex(EntryId))
	{
		Snapshot.SlotTypes.SetNum(EntryId + 1);
	}
	TArray<FSlotInfor>& LaneSlots = Snapshot.SlotTypes[EntryId].LaneSlots;
	if (LaneSlots.Num() <= SlotIndex)
	{
		const int32 PreviousCount = LaneSlots.Num();
		LaneSlots.SetNum(SlotIndex + 1);
		for (int32 NewIndex = PreviousCount; NewIndex < LaneSlots.Num(); ++NewIndex)
		{
			LaneSlots[NewIndex].bIsConfigured = false;
		}
	}
	return &LaneSlots[SlotIndex];
}

bool FZoneShapeSnapshot::SetSlotTypeForEntry(const int32 EntryId, const int32 SlotIndex, const FZoneLaneSlotType Type)
{
	FSlotInfor Preset;
	if (!Preset.SetPresetType(Type))
	{
		return false;
	}
	FSlotInfor* Slot = GetEditableSlotForEntry(*this, EntryId, SlotIndex);
	return Slot != nullptr && Slot->SetPresetType(Type);
}

bool FZoneShapeSnapshot::SetSlotTurnMaskForEntry(const int32 EntryId, const int32 SlotIndex, const int32 TurnMask)
{
	if (!FSlotInfor::IsValidTurnMask(TurnMask))
	{
		return false;
	}
	FSlotInfor* Slot = GetEditableSlotForEntry(*this, EntryId, SlotIndex);
	return Slot != nullptr && Slot->SetAllowedTurns(TurnMask);
}

bool FZoneShapeSnapshot::IsTransitionPolygon() const
{
	const TArray<FZoneShapePoint>& ActivePoints = (AdjustedPoints.Num() == Points.Num() && AdjustedPoints.Num() > 0)
		? AdjustedPoints : Points;
	return ShapeType == FZoneShapeType::Polygon
		&& ActivePoints.Num() == 2
		&& ActivePoints[0].Type == FZoneShapePointType::LaneProfile
		&& ActivePoints[1].Type == FZoneShapePointType::LaneProfile;
}

float FZoneGraphBuildSettings::GetLaneTessellationTolerance(const FZoneGraphTagMask LaneTags) const
{
	float Tolerance = CommonTessellationTolerance;

	for (const FZoneGraphTessellationSettings& Settings : SpecificTessellationTolerances)
	{
		if (Settings.LaneFilter.Pass(LaneTags))
		{
			Tolerance = Settings.TessellationTolerance;
			break;
		}
	}
	return Tolerance;
}

EZoneShapeLaneConnectionRestrictions FZoneGraphBuildSettings::GetConnectionRestrictions(const FZoneGraphTagMask ZoneTags,
																						const FZoneLaneProfileRef& SourceLaneProfile, const int32 SourceOutgoingConnection,
																						const FZoneLaneProfileRef& DestinationLaneProfile, const int32 DestinationIncomingConnection) const
{
	EZoneShapeLaneConnectionRestrictions Result = EZoneShapeLaneConnectionRestrictions::None;

	auto DoesEntryCountMatch = [](const EZoneGraphLaneRoutingCountRule Rule, const int32 Count) -> bool
	{
		switch (Rule)
		{
		case EZoneGraphLaneRoutingCountRule::Any:
			return true;
		case EZoneGraphLaneRoutingCountRule::One:
			return Count == 1;
		case EZoneGraphLaneRoutingCountRule::Many:
			return Count > 1;
		default:
			checkf(false, TEXT("Unhandled case %s"), *StaticEnum<EZoneGraphLaneRoutingCountRule>()->GetNameStringByValue(int64(Rule)));
		}
		return false;
	};
	
	for (const FZoneGraphLaneRoutingRule& Rule : PolygonRoutingRules)
	{
		if (Rule.bEnabled
			&& Rule.ZoneTagFilter.Pass(ZoneTags)
			&& Rule.SourceLaneProfile == SourceLaneProfile
			&& Rule.DestinationLaneProfile == DestinationLaneProfile
			&& DoesEntryCountMatch(Rule.SourceOutgoingConnections, SourceOutgoingConnection)
			&& DoesEntryCountMatch(Rule.DestinationIncomingConnections, DestinationIncomingConnection))
		{
			Result |= EZoneShapeLaneConnectionRestrictions(Rule.ConnectionRestrictions);
		}
	}
	
	return Result;
}
