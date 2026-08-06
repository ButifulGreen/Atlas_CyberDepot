// Copyright Epic Games, Inc. All Rights Reserved.

#include "Agent/FactoryAgentBase.h"
#include "Atlas_CyberDepot.h"
#include "Agent/FactoryAIController.h"
#include "Infrastructure/IdleWaitingZone.h"
#include "Navigation/FactoryNavWaypoint.h"
#include "Navigation/FactoryWaypointNavigationSubsystem.h"
#include "EventBus/FactoryEventBusSubsystem.h"
#include "Navigation/PathFollowingComponent.h"
#include "Engine/OverlapResult.h"
#include "Assignment/OutboundDispatchSubsystem.h"
#include "Assignment/SmartFactoryManager.h"
#include "Repair/RepairProgressComponent.h"
#include "Net/UnrealNetwork.h"
#include "TimerManager.h"
#include "DrawDebugHelpers.h"
#include "Components/CapsuleComponent.h"

namespace
{
	FString GetAgentTypeShortName(EActorType ActorType)
	{
		switch (ActorType)
		{
		case EActorType::AtlasRobot:
			return TEXT("Atlas");
		case EActorType::TransportRobot:
			return TEXT("Transport");
		case EActorType::NPCHuman:
			return TEXT("NPC");
		default:
			return TEXT("Agent");
		}
	}
}

AFactoryAgentBase::AFactoryAgentBase()
{
	bReplicates = true;
	PrimaryActorTick.bCanEverTick = true;
}

void AFactoryAgentBase::Tick(float DeltaTime)
{
	Super::Tick(DeltaTime);

	// 버그 수정(사용자 리포트, 실기 테스트) — 권한 게이트(아래 이른 return) 이전에 둬야 클라이언트에서도
	// 실행된다. 각자 자기가 보는 값을 독립적으로 리플레이 스냅샷으로 발행한다. 원래 CurrentState==Moving
	// 기준이었는데, 이건 AI 디스패치(TryRequestWaypointRoute 등)가 명시적으로 SetState(Moving)을 부를
	// 때만 참이 된다 — 플레이어가 NPC를 빙의해서 Enhanced Input으로 직접 걸어다니는 경우(이 게임의 핵심
	// 조작 방식)는 AddMovementInput만 호출할 뿐 SetState를 전혀 거치지 않아 CurrentState가 계속 Idle에
	// 머물러 있고, 그 동안은 스냅샷이 단 하나도 발행되지 않았다(3분간 플레이해도 파일이 빈 채로 남은
	// 원인). "AI가 이동을 의도했는지"가 아니라 "실제로 움직이고 있는지"를 봐야 하므로 속도 기준으로
	// 바꾼다 — AI 디스패치든 플레이어 조작이든 동일하게 잡힌다.
	if (GetVelocity().SizeSquared() > KINDA_SMALL_NUMBER)
	{
		ReplaySnapshotAccumulatedSeconds += DeltaTime;
		if (ReplaySnapshotAccumulatedSeconds >= ReplaySnapshotIntervalSeconds)
		{
			ReplaySnapshotAccumulatedSeconds = 0.f;
			PublishReplaySnapshot();
		}
	}
	else
	{
		ReplaySnapshotAccumulatedSeconds = 0.f;
	}

	if (HasAuthority() && CurrentState == EAgentState::Working)
	{
		OnWorkingTick(DeltaTime);
	}

	// 버그 수정(사용자 지시) — 제자리 회전도 서버 권한 로직(리플리케이트되는 회전이라 클라이언트가
	// 직접 SetActorRotation하면 서버 값과 충돌한다). 목표 각도까지 다 돌면 보류해뒀던 이동을 재요청한다.
	if (HasAuthority() && bIsTurningInPlace)
	{
		const FRotator CurrentYawOnly(0.f, GetActorRotation().Yaw, 0.f);
		const FRotator TargetYawOnly(0.f, PendingTurnTargetYaw, 0.f);
		const FRotator NewRotation = FMath::RInterpConstantTo(CurrentYawOnly, TargetYawOnly, DeltaTime, GetTurnInPlaceAngularSpeedDegrees());
		SetActorRotation(NewRotation);

		if (NewRotation.Equals(TargetYawOnly, 0.5f))
		{
			bIsTurningInPlace = false;
			if (bTurnInPlaceHasPendingMove)
			{
				if (AFactoryAIController* AIController = Cast<AFactoryAIController>(GetController()))
				{
					AIController->RequestMoveWithFilter(PendingTurnMoveDestination, bPendingTurnMovePreciseArrival);
				}
			}

			OnTurnInPlaceCompleted();
		}
	}

	// 웨이포인트 그래프 구간 조기 전환 — 서버 권한 로직(예약/이동 명령 모두 서버 전용 부기 값).
	if (HasAuthority() && CurrentState == EAgentState::Moving)
	{
		TryEarlyAdvanceGraphHop();
	}

	// 정적 지오메트리 정지 감지(최후의 안전망)는 서버 권한 로직이라 서버에서만 수행한다.
	// Pause(안전거리/FinalHop 트레이스로 대기 중)도 Moving과 함께 대상에 포함 — 정지 이유가 다를 뿐
	// 여전히 "이동 의도가 있는데 못 가는 중"이라 같은 판정을 받아야 한다.
	if (!HasAuthority() || (CurrentState != EAgentState::Moving && CurrentState != EAgentState::Pause))
	{
		BlockedTimer = 0.f;
		LastBlockedRecoveryAttemptSeconds = 0.f;
		bLoggedFinalHopBlockedWait = false;
		return;
	}

	// 버그 수정(사용자 리포트, 2026-08-07) — 아래 세 대기는 "막힌 것"이 아니라 정상적인 대기다. 예전엔
	// 강제 재탐색 조건에서만 제외하고 BlockedTimer는 계속 누적시켰는데, 그러면 대기가 풀려 이동을
	// 시작하는 순간 이미 임계치를 훌쩍 넘긴 타이머가 곧바로 발동해 방금 확보한 경로를 통째로 버렸다
	// (실측: Transport-03이 다음 홉 예약을 7초 기다린 뒤 이동을 시작하자마자 "7.1초 이상 정지 감지"로
	// 64홉 경로를 버리고 엉뚱한 시작 노드에서 29홉 경로를 새로 짬 — 사용자가 관찰한 "연결된 웨이포인트를
	// 무시하고 멀리 떨어진 곳으로 이동"의 원인). 대기 중에는 타이머 자체를 0으로 유지한다.
	if (bAwaitingWaitboundClearance || bIsWaitingForNextHopReservation || bIsTurningInPlace)
	{
		BlockedTimer = 0.f;
		LastBlockedRecoveryAttemptSeconds = 0.f;
		bLoggedFinalHopBlockedWait = false;
		return;
	}

	const bool bIsStationary = GetVelocity().SizeSquared() < KINDA_SMALL_NUMBER;
	if (!bIsStationary)
	{
		BlockedTimer = 0.f;
		LastBlockedRecoveryAttemptSeconds = 0.f;
		bLoggedFinalHopBlockedWait = false;
		return;
	}

	BlockedTimer += DeltaTime;
	if (BlockedTimer >= BlockedThresholdSeconds)
	{
		// 버그 수정(사용자 요청, 대비책) — 그래프 구간/FinalHop 안전 트레이스 둘 다 AFactoryAgentBase
		// 파생 액터만 감지 대상이라(Cast 실패 시 그냥 무시), 선반 같은 정적 지오메트리에 막히면 아무
		// 것도 감지되지 않아 Pause도 안 걸리고 영구 정지할 수 있다. Pause(대기+재확인, 자체 타임아웃 로직
		// 보유)는 제외하고 — 겉으로 "이동 중"이라면서 실제로는 BlockedThresholdSeconds 넘게 안 움직인
		// 경우만, 원인을 가리지 않고 이 간격으로 주기적으로 강제 재탐색을 시도한다. 근본 원인 진단 없이
		// 넣는 최후의 안전망이다.
		// Waitbound/다음 홉 대기/제자리 회전은 위에서 이미 걸러져 여기까지 오지 않는다(그 대기들은
		// 스스로 재시도·타임아웃 로직을 갖고 있어 이 안전망이 끼어들면 안 된다).
		if (CurrentState == EAgentState::Moving &&
			BlockedTimer - LastBlockedRecoveryAttemptSeconds >= BlockedRecoveryRetryIntervalSeconds)
		{
			LastBlockedRecoveryAttemptSeconds = BlockedTimer;

			// 버그 수정(사용자 리포트, 2026-08-07 4차) — 최종 지점 코앞에서 짝/작업을 기다리는 중이면
			// 재탐색이 아니라 대기가 정답이다(경위는 FinalHopBlockedRerouteMinDistance 주석 참고).
			if (TravelPhase == EWaypointTravelPhase::FinalHop &&
				FVector::DistSquared2D(GetActorLocation(), PendingFinalHopTarget) <= FMath::Square(FinalHopBlockedRerouteMinDistance))
			{
				// 정체 한 번당 한 줄만 남긴다 — 2초마다 찍으면 한 로봇이 수십 줄로 다른 로그를 덮는다.
				UE_CLOG(!bLoggedFinalHopBlockedWait, LogFactoryDispatch, Log,
					TEXT("[Nav] %s 최종 지점 %.0f 앞에서 정지 — 강제 재탐색 보류(짝/작업 대기로 판단). 풀릴 때까지 대기"),
					*DisplayName, FVector::Dist2D(GetActorLocation(), PendingFinalHopTarget));
				bLoggedFinalHopBlockedWait = true;
				return;
			}

			UE_LOG(LogFactoryDispatch, Warning, TEXT("[Nav] %s %.1f초 이상 정지 감지(정적 장애물 등 트레이스로 못 잡는 경우 대비) — 강제 재탐색"),
				*DisplayName, BlockedTimer);
			AbandonWaypointRouteAndReroute();
		}
	}
}

bool AFactoryAgentBase::TryBeginTurnInPlaceBeforeMoving(const FVector& Destination, AFactoryAIController* AIController, bool bPreciseArrival)
{
	if (!ShouldTurnInPlaceBeforeMoving())
	{
		return false;
	}

	const FVector ToTargetFlat = (Destination - GetActorLocation()) * FVector(1.f, 1.f, 0.f);
	if (ToTargetFlat.SizeSquared() < KINDA_SMALL_NUMBER)
	{
		// 목적지가 사실상 지금 위치와 같으면 향할 방향 자체가 없다 — 회전 없이 그대로 이동 진행.
		return false;
	}

	const float TargetYaw = ToTargetFlat.Rotation().Yaw;
	const float AngleDelta = FMath::Abs(FMath::FindDeltaAngleDegrees(GetActorRotation().Yaw, TargetYaw));
	if (AngleDelta <= GetTurnInPlaceAngleThresholdDegrees())
	{
		return false;
	}

	bIsTurningInPlace = true;
	bTurnInPlaceHasPendingMove = true;
	PendingTurnTargetYaw = TargetYaw;
	PendingTurnMoveDestination = Destination;
	bPendingTurnMovePreciseArrival = bPreciseArrival;
	return true;
}

float AFactoryAgentBase::ComputeYawToFaceLocation(const FVector& TargetLocation) const
{
	const FVector ToTargetFlat = (TargetLocation - GetActorLocation()) * FVector(1.f, 1.f, 0.f);
	if (ToTargetFlat.SizeSquared() <= KINDA_SMALL_NUMBER)
	{
		UE_LOG(LogFactoryDispatch, Warning, TEXT("[%s] 바라볼 각도 계산 실패 — 목표(%s)가 수평상 현재 위치와 겹침. 현재 각도 유지"),
			*DisplayName, *TargetLocation.ToString());
		return GetActorRotation().Yaw;
	}

	return ToTargetFlat.Rotation().Yaw;
}

void AFactoryAgentBase::BeginTurnInPlaceToFaceRotation(float TargetYaw)
{
	bIsTurningInPlace = true;
	bTurnInPlaceHasPendingMove = false;
	PendingTurnTargetYaw = TargetYaw;
}

float AFactoryAgentBase::GetTurnInPlaceYawRate() const
{
	if (!bIsTurningInPlace)
	{
		return 0.f;
	}

	// Tick의 RInterpConstantTo는 항상 이 각속도로 돌므로, 남은 각도의 부호만 붙이면 실제 각속도가 된다.
	const float RemainingDelta = FMath::FindDeltaAngleDegrees(GetActorRotation().Yaw, PendingTurnTargetYaw);
	return FMath::Sign(RemainingDelta) * GetTurnInPlaceAngularSpeedDegrees();
}

float AFactoryAgentBase::GetLocomotionSpeed() const
{
	const float GroundSpeed = GetVelocity().Size2D();
	if (GroundSpeed > KINDA_SMALL_NUMBER)
	{
		return GroundSpeed;
	}

	return bIsTurningInPlace ? TurnInPlaceLocomotionSpeed : 0.f;
}

float AFactoryAgentBase::GetTurnInPlaceDirection() const
{
	if (!bIsTurningInPlace)
	{
		return 0.f;
	}

	// 오른쪽으로 돌면 오른쪽 걸음이 나와야 하므로 각속도 부호를 그대로 쓴다.
	return FMath::Sign(GetTurnInPlaceYawRate()) * TurnInPlaceStrafeDirection;
}

void AFactoryAgentBase::BeginPlay()
{
	Super::BeginPlay();

	// 성능 수정(v1.0.0 정리) — 트립 짝 조회/배차 스윕이 매번 월드 전체를 스캔하지 않도록 여기서 스스로
	// 등록한다(UOutboundDispatchSubsystem::RegisterAgent 주석 참고). 서브시스템의 OnWorldBeginPlay는
	// 엔진상 액터 BeginPlay보다 먼저 실행되므로 이 시점엔 항상 존재한다.
	if (UWorld* World = GetWorld())
	{
		if (UOutboundDispatchSubsystem* Dispatch = World->GetSubsystem<UOutboundDispatchSubsystem>())
		{
			Dispatch->RegisterAgent(this);
		}
	}

	if (HasAuthority() && !AgentID.IsValid())
	{
		AgentID = FGuid::NewGuid();
	}

	// 사용자 지시 — 로그/아웃라이너 이름 통일. 서버가 타입별 일련번호를 한 번만 매기고, OnRep_DisplayName이
	// (서버 자신은 명시 호출, 클라이언트는 리플리케이션으로 자동 호출) 아웃라이너 라벨까지 맞춘다.
	if (HasAuthority() && DisplayName.IsEmpty())
	{
		if (AMSmartFactoryManager* Manager = GetWorld()->GetGameState<AMSmartFactoryManager>())
		{
			const int32 Number = Manager->AllocateNextAgentDisplayNumber(AgentType);
			DisplayName = FString::Printf(TEXT("%s-%02d"), *GetAgentTypeShortName(AgentType), Number);
		}
		else
		{
			UE_LOG(LogFactoryDispatch, Warning, TEXT("[%s] DisplayName 할당 실패 — AMSmartFactoryManager(GameState)를 못 찾음"), *GetName());
		}
		OnRep_DisplayName();
	}

	// Docs에 없는 구현값 — 정비 임계치 테스트용. GetRepairComponent()가 있는(=Atlas/TransportRobot) 에이전트만 표시.
	// 버그 수정(사용자 지시) — 기존 1초 주기는 로봇이 이동하면 표시가 허공에 남았다가 새 위치에 다시
	// 그려지는 것처럼 보였다. 0.1초로 줄여 눈에 띄게 끊기지 않도록 한다.
	// v1.0.0 정리 — bShowOperationCountDebugLabel이 꺼져 있으면 타이머 자체를 걸지 않는다.
	if (bShowOperationCountDebugLabel && GetRepairComponent())
	{
		GetWorldTimerManager().SetTimer(DebugOperationCountTimerHandle, this, &AFactoryAgentBase::DrawDebugOperationCountLabel, 0.1f, true);
	}

	// Docs/08_Navigation.md — 안전거리 감지도 GetRepairComponent()가 있는(=Atlas/TransportRobot)
	// 에이전트만 대상(NPC는 스코프 밖, 기존 Detour Crowd 그대로 유지). 서버 권한에서만 판정한다.
	if (HasAuthority() && GetRepairComponent())
	{
		GetComponents<USafetyTraceMarkerComponent>(SafetyTraceMarkers);
		GetWorldTimerManager().SetTimer(SafetyTraceTimerHandle, this, &AFactoryAgentBase::RunSafetyTraceCheck, SafetyTraceIntervalSeconds, true);
	}
}

void AFactoryAgentBase::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	if (UWorld* World = GetWorld())
	{
		if (UOutboundDispatchSubsystem* Dispatch = World->GetSubsystem<UOutboundDispatchSubsystem>())
		{
			Dispatch->UnregisterAgent(this);
		}
	}

	Super::EndPlay(EndPlayReason);
}

void AFactoryAgentBase::DrawDebugOperationCountLabel()
{
	// 버그 수정(사용자 리포트) — DrawDebugString은 SetActorHiddenInGame과 무관하게 계속 그려진다(월드 좌표에
	// 직접 찍는 별개의 호출이라 컴포넌트 가시성을 안 따름). 리플레이 재생 중 실제 로봇을 숨겨도 이 이름표만
	// 허공에 남아있던 원인 — 숨겨진 동안은 아예 그리지 않는다.
	if (IsHidden() || !GetCapsuleComponent())
	{
		return;
	}

	// 버그 수정(사용자 지시) — 실기 테스트 중 임계치 수치만으로는 지금 고장난 로봇이 어느 것인지 한눈에
	// 구분이 안 됐다. Broken 상태면 빨간색으로 표시해 바로 식별 가능하게 한다.
	// 사용자 지시 — DisplayName도 같이 표시해 아웃라이너/로그를 안 열어도 화면만 보고 어느 로봇인지 바로
	// 식별 가능하게 한다. Duration(0.15초)은 갱신 주기(0.1초)보다 살짝 길게 잡아 다음 갱신 전에 사라지는
	// 깜빡임 없이 자연스럽게 이어지도록 한다.
	const FVector Location = GetCapsuleComponent()->GetComponentLocation() + FVector(0.f, 0.f, 80.f);
	const FColor LabelColor = (CurrentState == EAgentState::Broken) ? FColor::Red : FColor::Yellow;
	const FString Label = FString::Printf(TEXT("%s (%d)"), *DisplayName, GetOperationCount());
	DrawDebugString(GetWorld(), Location, Label, nullptr, LabelColor, 0.15f, false, 1.3f);
}

void AFactoryAgentBase::SetState(EAgentState NewState)
{
	if (CurrentState == NewState)
	{
		return;
	}

	// 디버그 편의 — 상태 전환 자체를 로그로 안 남기고 있어서, "이 로봇이 실제로 Working까지 갔는지"를
	// 확인하려면 매번 다른 로직의 로그를 조합해 추측해야 했다. 모든 에이전트(아틀라스/배송로봇/NPC)에
	// 공용이라 여기 한 곳에서 남기면 어디서든 "[에이전트명] 상태 전환"으로 검색해 타임라인을 바로 본다.
	UE_LOG(LogFactoryDispatch, Log, TEXT("[%s] 상태 전환 %s → %s"),
		*DisplayName, *UEnum::GetValueAsString(CurrentState), *UEnum::GetValueAsString(NewState));

	CurrentState = NewState;

	// 서버 자신에게는 OnRep이 자동 호출되지 않으므로 명시적으로 호출
	if (HasAuthority())
	{
		OnRep_CurrentState();
	}
}

void AFactoryAgentBase::AssignHomeIdleZoneSlot(AIdleWaitingZone* Zone, int32 SlotIndex)
{
	HomeIdleZone = Zone;
	HomeSlotIndex = SlotIndex;
}

bool AFactoryAgentBase::TryHeadToIdleZone()
{
	if (bIsParkedInIdleZone || bIsHeadingToIdleZone)
	{
		return true;
	}

	AIdleWaitingZone* Zone = HomeIdleZone.Get();
	if (!Zone || HomeSlotIndex < 0)
	{
		return false;
	}

	if (!Cast<AFactoryAIController>(GetController()))
	{
		return false;
	}

	FTransform SlotTransform;
	if (!Zone->GetHomeSlotTransform(HomeSlotIndex, SlotTransform))
	{
		return false;
	}

	bIsHeadingToIdleZone = true;
	SetState(EAgentState::Moving);

	// 버그 수정(회피 재설계) — 선반/트레이/대기실 이탈과 동일한 원칙으로 통일. 고정 AccessWaypoint를
	// 참조하던 방식을 버리고, 목표 마커(홈 슬롯 위치) 기준으로 가장 가깝고 실제로 도달 가능한
	// 웨이포인트를 매번 동적으로 찾는다. 실패 시 직행 폴백 없이 TryRequestWaypointRoute 내부 재시도에만 맡긴다.
	TryRequestWaypointRoute(nullptr, SlotTransform.GetLocation());
	return true;
}

UFactoryWaypointNavigationSubsystem* AFactoryAgentBase::GetWaypointNavSubsystem() const
{
	UWorld* World = GetWorld();
	return World ? World->GetSubsystem<UFactoryWaypointNavigationSubsystem>() : nullptr;
}

void AFactoryAgentBase::ReleaseWaypointReservations(int32 FromIndex, int32 ToIndex)
{
	for (int32 Index = FMath::Max(FromIndex, 0); Index <= ToIndex; ++Index)
	{
		if (!PendingWaypointRoute.IsValidIndex(Index))
		{
			continue;
		}
		if (AFactoryNavWaypoint* HeldNode = PendingWaypointRoute[Index].Get())
		{
			// IsOccupiedBy 확인 후에만 로그를 남긴다 — 내가 쥔 적 없는 노드에 Release를 부르는 건
			// (룩어헤드가 아직 못 미친 구간 등) 정상이고, 그때까지 로그를 찍으면 노이즈만 된다.
			if (HeldNode->IsOccupiedBy(this))
			{
				HeldNode->Release(this);
				UE_LOG(LogFactoryDispatch, Verbose, TEXT("[Nav] %s 예약 반납 — %s(인덱스 %d)"),
					*DisplayName, *HeldNode->GetName(), Index);
			}
		}
	}
}

AFactoryNavWaypoint* AFactoryAgentBase::GetAwaitedWaypoint() const
{
	if (!bIsWaitingForNextHopReservation || !PendingWaypointRoute.IsValidIndex(WaypointRouteIndex))
	{
		return nullptr;
	}
	return PendingWaypointRoute[WaypointRouteIndex].Get();
}

bool AFactoryAgentBase::TryDetectReservationDeadlock(TArray<AFactoryAgentBase*>& OutCycle)
{
	OutCycle.Reset();
	OutCycle.Add(this);

	// 버그 수정(사용자 리포트, 2026-08-07) — 예전엔 "this로 되돌아오는가"만 봤다. 그래서 **나를 포함하지
	// 않는 순환**(A→B→C→B)에 사슬이 닿으면 그 안을 계속 돌다 깊이 제한에 걸려 포기했다(실측:
	// "대기 사슬이 32대를 넘어 순환 판정을 포기"). 그 상태의 로봇은 순환의 일부가 아니라 순환 **뒤에
	// 줄 서 있는** 것이라 양보해도 아무것도 안 풀린다 — 방문 집합으로 즉시 구분해 빠져나온다.
	TSet<const AFactoryAgentBase*> VisitedAgents;
	VisitedAgents.Add(this);

	// 방문 집합이 있으면 사슬은 에이전트 수만큼만 늘어나지만, 잘못된 상태에서 무한 루프가 되는 일은
	// 확실히 막아둔다 — 이 함수는 예약 실패 때마다(초당 1회 규모) 도는 경로다.
	constexpr int32 MaxChainDepth = 32;

	const AFactoryAgentBase* Current = this;
	for (int32 Depth = 0; Depth < MaxChainDepth; ++Depth)
	{
		const AFactoryNavWaypoint* Awaited = Current->GetAwaitedWaypoint();
		if (!Awaited)
		{
			// 사슬이 끊겼다 — 이 앞의 누군가는 대기 중이 아니라 곧 움직인다. 교착이 아니다.
			return false;
		}

		AFactoryAgentBase* NextAgent = Awaited->GetOccupant();
		if (!NextAgent)
		{
			// 방금 비었다 — 다음 재시도에서 잡힌다.
			return false;
		}

		if (NextAgent == this)
		{
			// 나로 되돌아왔다 = 순환. 2대 이상이어야 의미가 있다(자기 자신만 있는 경우는 있을 수 없다).
			return OutCycle.Num() >= 2;
		}

		if (VisitedAgents.Contains(NextAgent))
		{
			// 나를 포함하지 않는 순환에 닿았다 — 나는 그 뒤에 줄 서 있을 뿐이라 양보 대상이 아니다.
			// 앞의 교착이 풀리면 자연히 이어지므로 대기/타임아웃에 맡긴다.
			return false;
		}

		VisitedAgents.Add(NextAgent);
		OutCycle.Add(NextAgent);
		Current = NextAgent;
	}

	UE_LOG(LogFactoryDispatch, Warning, TEXT("[Nav] %s 대기 사슬이 %d대를 넘어 순환 판정을 포기 — 타임아웃(%.1f초)에 맡긴다"),
		*DisplayName, MaxChainDepth, NextHopWaitTimeoutSeconds);
	return false;
}

bool AFactoryAgentBase::IsStalledOnGraph() const
{
	return bIsWaitingForNextHopReservation || bAwaitingWaitboundClearance
		|| CurrentState == EAgentState::Pause || CurrentState == EAgentState::Broken;
}

bool AFactoryAgentBase::IsWaypointOnRemainingRoute(const AFactoryNavWaypoint* Waypoint) const
{
	if (!Waypoint || TravelPhase != EWaypointTravelPhase::TraversingGraph)
	{
		return false;
	}

	for (int32 Index = FMath::Max(WaypointRouteIndex - 1, 0); Index < PendingWaypointRoute.Num(); ++Index)
	{
		if (PendingWaypointRoute[Index].Get() == Waypoint)
		{
			return true;
		}
	}
	return false;
}

void AFactoryAgentBase::YieldForReservationDeadlock(const TArray<AFactoryAgentBase*>& Cycle, AFactoryNavWaypoint* ContestedNode)
{
	FString CycleDescription;
	for (const AFactoryAgentBase* Member : Cycle)
	{
		if (!CycleDescription.IsEmpty())
		{
			CycleDescription += TEXT(" -> ");
		}
		CycleDescription += Member ? Member->DisplayName : TEXT("(무효)");
	}

	UE_LOG(LogFactoryDispatch, Warning, TEXT("[Nav] %s 순환 대기 감지(%d대: %s) — 내가 양보한다"),
		*DisplayName, Cycle.Num(), *CycleDescription);

	// 재계획에 쓸 값들을 먼저 뽑아둔다 — TryRequestWaypointRoute가 맨 앞에서 경로 배열을 비운다.
	AFactoryNavWaypoint* CurrentNode = PendingWaypointRoute.IsValidIndex(WaypointRouteIndex - 1)
		? PendingWaypointRoute[WaypointRouteIndex - 1].Get()
		: nullptr;
	AFactoryNavWaypoint* RetryTarget = PendingWaypointRoute.Num() > 0 ? PendingWaypointRoute.Last().Get() : nullptr;
	const FVector RetryFinalHopTarget = PendingFinalHopTarget;
	// 사슬의 두 번째가 곧 "내가 기다리는 노드를 쥔 상대"다(TryDetectReservationDeadlock이 그 순서로 담는다).
	const AFactoryAgentBase* Blocker = Cycle.IsValidIndex(1) ? Cycle[1] : nullptr;

	// 1단계 — 우회 경로 재탐색. 예약을 미리 반납하지 않는다: 내가 서 있는 노드를 비우면 상대가 그대로
	// 밀고 들어올 뿐 순환은 안 풀린다(실측: Atlas-03이 Atlas-08 자리로 진입하려고 계속 움찔거림).
	// TryRequestWaypointRoute는 반납과 출발 노드 재예약을 같은 프레임에 처리하므로 끼어들 틈이 없다.
	TryRequestWaypointRoute(RetryTarget, RetryFinalHopTarget);

	const AFactoryNavWaypoint* NewFirstHop = PendingWaypointRoute.IsValidIndex(1) ? PendingWaypointRoute[1].Get() : nullptr;
	if (NewFirstHop && NewFirstHop != ContestedNode)
	{
		// 실제로 다른 길을 찾았다 — 여기서 끝.
		return;
	}

	// 2단계 — 우회로가 없다(재탐색해도 같은 노드로 되돌아옴). 사용자 지시(2026-08-07): 목표로 가는 경로를
	// 잠시 보류하고 옆으로 비켜서서 상대가 지나갈 길을 연다.
	TryStepAsideFromNode(CurrentNode, ContestedNode, Blocker, RetryTarget, RetryFinalHopTarget);
}

bool AFactoryAgentBase::TryStepAsideFromNode(AFactoryNavWaypoint* CurrentNode, const AFactoryNavWaypoint* ContestedNode,
	const AFactoryAgentBase* Blocker, AFactoryNavWaypoint* ResumeTarget, const FVector& ResumeFinalHopTarget)
{
	AFactoryAIController* AIController = Cast<AFactoryAIController>(GetController());
	if (!CurrentNode || !AIController)
	{
		UE_LOG(LogFactoryDispatch, Warning, TEXT("[Nav] %s 길 터주기 불가 — 현재 노드(%s) 또는 AIController 없음"),
			*DisplayName, CurrentNode ? *CurrentNode->GetName() : TEXT("없음"));
		return false;
	}

	// 비켜설 곳: 지금 서 있는 노드의 이웃 중 (1) 경합 노드가 아니고 (2) 내 타입이 쓸 수 있고
	// (3) 비어 있고 (4) 상대가 앞으로 지나갈 경로 위가 아닌 노드. (4)를 빼면 비켜선 자리가 다시
	// 길목이 돼 같은 교착이 한 칸 옆에서 반복된다.
	AFactoryNavWaypoint* SideNode = nullptr;
	for (const TObjectPtr<AFactoryNavWaypoint>& NeighborPtr : CurrentNode->ConnectedWaypoints)
	{
		AFactoryNavWaypoint* Neighbor = NeighborPtr;
		if (!Neighbor || Neighbor == ContestedNode || !Neighbor->IsUsableBy(AgentType) || Neighbor->IsOccupied())
		{
			continue;
		}
		if (Blocker && Blocker->IsWaypointOnRemainingRoute(Neighbor))
		{
			continue;
		}
		SideNode = Neighbor;
		break;
	}

	if (!SideNode)
	{
		UE_LOG(LogFactoryDispatch, Warning, TEXT("[Nav] %s 길 터주기 실패 — %s의 이웃 중 비켜설 빈 노드가 없다(외길/혼잡). 대기 타임아웃에 맡긴다"),
			*DisplayName, *CurrentNode->GetName());
		return false;
	}

	// 지금까지의 경로 상태(예약/타이머)를 정리한 뒤 2노드 임시 경로를 새로 세운다.
	AbandonAnyActiveWaypointRoute();

	if (!SideNode->TryReserve(this))
	{
		UE_LOG(LogFactoryDispatch, Warning, TEXT("[Nav] %s 길 터주기 실패 — 비켜설 노드(%s)를 그 사이 다른 로봇이 선점"),
			*DisplayName, *SideNode->GetName());
		// 경로를 잃은 채로 끝나지 않도록 원래 목표로 곧장 다시 계획한다.
		TryRequestWaypointRoute(ResumeTarget, ResumeFinalHopTarget);
		return false;
	}

	PendingWaypointRoute.Reset(2);
	PendingWaypointRoute.Add(CurrentNode);
	PendingWaypointRoute.Add(SideNode);
	WaypointRouteIndex = 1;
	WaypointReservedUpToIndex = 1;
	// 내가 서 있는 노드도 다시 쥔다(트레일링 예약) — 실패해도 이미 그 위에 있으므로 진행에는 지장 없다.
	CurrentNode->TryReserve(this);

	bIsSteppingAside = true;
	StepAsideResumeTarget = ResumeTarget;
	StepAsideResumeFinalHopTarget = ResumeFinalHopTarget;
	TravelPhase = EWaypointTravelPhase::TraversingGraph;
	PendingFinalHopTarget = ResumeFinalHopTarget;
	SetState(EAgentState::Moving);

	UE_LOG(LogFactoryDispatch, Warning, TEXT("[Nav] %s 길 터주기 — %s가 지나가도록 %s로 비켜선다(원래 목표는 도착 후 재계획)"),
		*DisplayName, Blocker ? *Blocker->DisplayName : TEXT("상대"), *SideNode->GetName());
	EmitMovementTrainingLog(SideNode->GetActorLocation(), SideNode);
	AIController->RequestMoveWithFilter(SideNode->GetActorLocation());
	return true;
}

void AFactoryAgentBase::AbandonAnyActiveWaypointRoute()
{
	// 버그 수정(룩어헤드 도입) — 예전엔 WaypointRouteIndex 노드 하나만 쥐고 있었지만, 지금은
	// WaypointLookaheadHopCount에 따라 WaypointReservedUpToIndex까지 여러 홉을 동시에 예약해둘 수 있다.
	// 전부 반납하지 않으면 앞서 확보해둔 홉들이 영구히 "점유됨"으로 남아 다른 로봇의 경로 탐색을 막는다.
	if (TravelPhase == EWaypointTravelPhase::TraversingGraph)
	{
		// 트레일링 예약(WaypointReservedUpToIndex 주석 참고) — 지나온 노드도 아직 쥐고 있으므로
		// WaypointRouteIndex - 1부터 반납해야 한다.
		ReleaseWaypointReservations(WaypointRouteIndex - 1, WaypointReservedUpToIndex);
	}

	PendingWaypointRoute.Reset();
	WaypointRouteIndex = 0;
	WaypointReservedUpToIndex = 0;
	NextHopWaitAccumulatedSeconds = 0.f;
	// 길 터주기 임시 경로도 여기서 끝난다 — 호출부(TryStepAsideFromNode)는 이 함수 뒤에 플래그를 세운다.
	bIsSteppingAside = false;
	TravelPhase = EWaypointTravelPhase::None;
	// 새 요청은 이전에 걸려있던 자동 재시도를 대체한다(안 그러면 오래된 재시도가 나중에 엉뚱하게 발동할 수 있음).
	GetWorldTimerManager().ClearTimer(WaypointRetryTimerHandle);
	bHasPendingWaypointRetry = false;
	// Waitbound 대기 중에 새 이동 의도가 끼어드는 경우도 동일하게 정리 — 위의 HeldNode->Release가 이미
	// Waitbound 노드 예약도 반납해준다(TravelPhase==TraversingGraph인 동안은 계속 그 노드를 쥐고 있으므로).
	GetWorldTimerManager().ClearTimer(WaitboundRecheckTimerHandle);
	bAwaitingWaitboundClearance = false;
	// 다음 홉 예약 재시도 대기 중이었다면 그것도 정리 — 안 그러면 이미 무효해진 인덱스를 나중에 참조한다.
	GetWorldTimerManager().ClearTimer(NextHopRetryTimerHandle);
	bIsWaitingForNextHopReservation = false;
	// 룩어헤드 확장 재시도도 동일하게 정리.
	GetWorldTimerManager().ClearTimer(LookaheadReservationTimerHandle);

	// Pause 지속시간 누적도 완전히 새로운 이동 의도로 초기화한다 — 뒤이어 호출되는 TryRequestWaypointRoute의
	// SetState(Moving)이 CurrentState==Pause였더라도 정상적으로 벗어나게 한다.
	PauseAccumulatedSeconds = 0.f;
}

bool AFactoryAgentBase::TryRequestWaypointRoute(AFactoryNavWaypoint* TargetWaypoint, const FVector& FinalHopTarget)
{
	// 버그 수정(사용자 리포트, 2026-08-07) — 그래프 이동 중 재탐색이면 시작점은 고민할 여지가 없다:
	// 지금 밟고 있는 노드다. 예전엔 그 정보를 버리고 위치 기준 후보 탐색에 맡겼는데, 그 탐색은
	// GetDirectionalTier(Outbound 우선)가 거리보다 앞서는 정렬이라 **로봇이 서 있는 노드 대신 멀리 있는
	// Outbound 노드**를 Route[0] 앵커로 잡았다. 그러면 곧바로 Route[1]로 MoveTo가 걸려 격자를 가로질러
	// (연결도 안 된 노드로 대각선 직행) 이동했다 — "라인을 벗어나 몇 홉 떨어진 웨이포인트로 다이렉트로
	// 간다"는 실기 리포트의 원인. AbandonAnyActiveWaypointRoute가 경로를 비우기 전에 뽑아둔다.
	// 버그 수정(사용자 리포트, 2026-08-07 2차) — 앵커를 WaypointRouteIndex-1로 고정했더니 "홉 사이를
	// 이동 중"일 때만 맞았다. 도착 직후 재계획(길 터주기 완료 등)에는 이미 WaypointRouteIndex 노드 위에
	// 서 있어서, 한 칸 뒤 노드를 앵커로 잡으면 새 경로의 첫 홉이 실제 위치에서 대각선으로 떨어진 곳이
	// 된다(실측: Atlas-03이 Atlas-04 점유 노드를 앵커로 잡음, Transport-03이 라인을 벗어나 대각선 이동).
	// 내가 실제로 쥐고 있는 노드 중 지금 위치에 가장 가까운 것을 고른다 — 전부 내 예약이라 그래프상
	// 정당한 앵커이고, 그중 가장 가까운 것이 곧 내가 서 있는(또는 방금 떠난) 노드다.
	AFactoryNavWaypoint* FixedStartWaypoint = nullptr;
	if (TravelPhase == EWaypointTravelPhase::TraversingGraph)
	{
		float BestAnchorDistSq = TNumericLimits<float>::Max();
		for (int32 Index = FMath::Max(WaypointRouteIndex - 1, 0); Index <= WaypointReservedUpToIndex; ++Index)
		{
			if (!PendingWaypointRoute.IsValidIndex(Index))
			{
				continue;
			}
			AFactoryNavWaypoint* HeldNode = PendingWaypointRoute[Index].Get();
			if (!HeldNode || !HeldNode->IsOccupiedBy(this))
			{
				continue;
			}
			const float DistSq = FVector::DistSquared2D(GetActorLocation(), HeldNode->GetActorLocation());
			if (DistSq < BestAnchorDistSq)
			{
				BestAnchorDistSq = DistSq;
				FixedStartWaypoint = HeldNode;
			}
		}
	}

	AbandonAnyActiveWaypointRoute();

	UFactoryWaypointNavigationSubsystem* NavSubsystem = GetWaypointNavSubsystem();
	AFactoryAIController* AIController = Cast<AFactoryAIController>(GetController());
	if (!NavSubsystem || !AIController)
	{
		UE_LOG(LogFactoryDispatch, Warning, TEXT("[Nav] %s TryRequestWaypointRoute 실패 — NavSubsystem 또는 AIController 없음"), *DisplayName);
		return false;
	}

	// 버그 수정 — 단일 최근접 웨이포인트만 시작점으로 시도하면, 마커 진입 전용이라 나가는 연결이 없는
	// 노드(Docs/08_Navigation.md의 Inbound "탈출 지점")가 우연히 가장 가까울 때 영구 실패했다. 가까운
	// 후보부터 순서대로 시도해 실제로 Target까지 뚫리는 시작점을 찾는다. TargetWaypoint가 없으면(슬롯/
	// 트레이마다 사람이 미리 지정해둔 고정 도킹 참조 대신) FinalHopTarget에 가장 가깝고 실제로 도달
	// 가능한 웨이포인트를 목표 쪽도 매번 동적으로 찾는다.
	TArray<AFactoryNavWaypoint*> Route;
	const bool bRouteFound = TargetWaypoint
		? NavSubsystem->FindPathFromNearestReachable(GetActorLocation(), TargetWaypoint, this, Route, /*bIgnoreOccupancy=*/false, FixedStartWaypoint)
		: NavSubsystem->FindPathToNearestMarkerWaypoint(GetActorLocation(), FinalHopTarget, this, Route, FixedStartWaypoint);

	if (!bRouteFound || Route.Num() == 0)
	{
		UE_LOG(LogFactoryDispatch, Warning, TEXT("[Nav] %s TryRequestWaypointRoute 실패 — 현재 위치(%s)에서 %s까지 경로 없음(모든 후보 웨이포인트 탐색 실패) — %.1f초 후 재시도"),
			*DisplayName, *GetActorLocation().ToString(), TargetWaypoint ? *TargetWaypoint->GetName() : *FinalHopTarget.ToString(), WaypointRetryIntervalSeconds);
		bHasPendingWaypointRetry = true;
		PendingRetryTargetWaypoint = TargetWaypoint;
		PendingRetryFinalHopTarget = FinalHopTarget;
		GetWorldTimerManager().SetTimer(WaypointRetryTimerHandle, this, &AFactoryAgentBase::RetryWaypointRoute, WaypointRetryIntervalSeconds, false);
		return false;
	}

	AFactoryNavWaypoint* StartWaypoint = Route[0];
	AFactoryNavWaypoint* ResolvedTarget = Route.Last();

	PendingWaypointRoute.Reset(Route.Num());
	for (AFactoryNavWaypoint* Waypoint : Route)
	{
		PendingWaypointRoute.Add(Waypoint);
	}
	PendingFinalHopTarget = FinalHopTarget;

	if (PendingWaypointRoute.Num() == 1)
	{
		// 이미 목표 웨이포인트 위 — 그래프 이동 없이 바로 최종 홉만 수행.
		UE_LOG(LogFactoryDispatch, Log, TEXT("[Nav] %s 이미 목표 웨이포인트(%s) 위 — 최종 홉만 수행"), *DisplayName, *ResolvedTarget->GetName());
		TravelPhase = EWaypointTravelPhase::FinalHop;
		WaypointRouteIndex = 0;
		SetState(EAgentState::Moving);
		EmitMovementTrainingLog(PendingFinalHopTarget, ResolvedTarget);
		// 최종 홉 = 실제로 멈춰서 작업하는 지점이므로 정밀 도착 판정.
		AIController->RequestMoveWithFilter(PendingFinalHopTarget, /*bPreciseArrival=*/true);
		return true;
	}

	// 버그 수정(사용자 리포트, 2026-08-07) — 예전엔 Route[0](지금 내가 올라서 있는 출발 노드)을 아예
	// 예약하지 않고 곧장 인덱스 1부터 시작했다. 그래서 로봇이 물리적으로 점유 중인 노드가 장부상 항상
	// 비어 있었고, 다른 로봇이 그 노드를 예약해 그대로 진입했다. 트레일링 예약의 시작점으로 먼저 잡는다.
	// 실패해도(다른 로봇이 이 노드를 쥔 채 아직 안 비켰다면) 이동 자체는 막지 않는다 — 나는 이미 여기
	// 서 있으므로 진입 판정이 의미가 없고, 첫 홉만 확보되면 빠져나갈 수 있다.
	if (AFactoryNavWaypoint* StartNode = PendingWaypointRoute[0].Get())
	{
		if (!StartNode->TryReserve(this))
		{
			UE_LOG(LogFactoryDispatch, Log, TEXT("[Nav] %s 출발 노드(%s, 점유자=%s) 예약 실패 — 앵커일 뿐 진입 판정 대상이 아니라 그대로 진행"),
				*DisplayName, *StartNode->GetName(), *StartNode->GetOccupantName());
		}
	}

	// 버그 수정(사용자 리포트, 2026-08-07 — 대기실 앞 4차선 통로에서 9대 정체) — 예전엔 여기서 첫 홉을
	// 직접 예약하고, 실패하면 **방금 찾은 경로를 통째로 버리고** 1초 뒤 처음부터 다시 짰다. 그 경로에는
	// 중간 홉이 가진 장치가 하나도 적용되지 않았다 — 트레일링 예약도, 순환 대기 감지도, 대기 타임아웃도
	// 전부 TryOccupyCurrentHopAndMove 안에만 있다. 대기실에서 동시에 출발하는 로봇들은 전부 이 첫 홉
	// 경로를 타므로, 혼잡할 때 매 초 새 경로를 뽑아대며 서로 엉키기만 했다(실측: Transport-05가
	// "첫 홉 예약 실패(경합)"만 수십 초 반복). 이제 첫 홉도 중간 홉과 완전히 같은 함수를 태운다.
	// 버그 수정(사용자 리포트, 2026-08-07 3차) — Route[0]은 "지금 서 있는 자리" 앵커라는 전제로 늘
	// 인덱스 1부터 이동했는데, 앵커가 실제 위치와 떨어져 있으면 그 전제가 깨져 Route[1]로 격자를
	// 가로질러 갔다(경위는 WaypointAnchorArrivalRadius 주석 참고). 앵커 위에 실제로 서 있을 때만
	// 건너뛰고, 아니면 Route[0]도 밟아야 할 홉으로 취급한다.
	const float AnchorDistance = FVector::Dist2D(GetActorLocation(), StartWaypoint->GetActorLocation());
	const bool bStandingOnAnchor = AnchorDistance <= WaypointAnchorArrivalRadius;

	UE_LOG(LogFactoryDispatch, Log, TEXT("[Nav] %s 경로 확정(%d개 노드) — %s → ... → %s(앵커 %s, %.0f 거리, %s)"),
		*DisplayName, PendingWaypointRoute.Num(), *StartWaypoint->GetName(), *ResolvedTarget->GetName(),
		*StartWaypoint->GetName(), AnchorDistance, bStandingOnAnchor ? TEXT("위에 서 있어 건너뜀") : TEXT("첫 홉으로 포함"));

	// 진단(사용자 리포트, 2026-08-07 5차 / 6차에 판정 기준 교체) — 후보 루프가 1순위 후보를 제치고 더 먼
	// 노드를 앵커로 잡았다면, 가까운 후보들에서 목표까지 경로가 없었다는 뜻이다(그 방향으로 그래프가 끊김).
	// 로봇은 그 앵커까지 그래프가 아니라 내비메시로 직행하므로 화면에서 격자를 가로지르는 것으로 보인다.
	// 절대 거리로 판정하지 않는 이유는 WaypointAnchorFallbackWarningDistance 주석 참고 — 작업구역이
	// 자유 이동 영역이라 앵커가 수백 유닛 떨어져 있는 것 자체는 정상이다.
	if (AFactoryNavWaypoint* NearestStartCandidate = NavSubsystem->FindNearestStartCandidate(GetActorLocation(), AgentType))
	{
		const float NearestCandidateDistance = FVector::Dist2D(GetActorLocation(), NearestStartCandidate->GetActorLocation());
		if (StartWaypoint != NearestStartCandidate &&
			(AnchorDistance - NearestCandidateDistance) > WaypointAnchorFallbackWarningDistance)
		{
			UE_LOG(LogFactoryDispatch, Warning,
				TEXT("[Nav] %s 앵커가 최근접 후보에서 밀렸다 — %s(%.0f)를 제치고 %s(%.0f)가 뽑혔다. 가까운 후보들에서 %s까지 그래프 경로가 없다는 뜻이니 레벨의 ConnectedWaypoints 배선(해당 방향 편도 누락)을 점검할 것"),
				*DisplayName, *NearestStartCandidate->GetName(), NearestCandidateDistance,
				*StartWaypoint->GetName(), AnchorDistance, *ResolvedTarget->GetName());
		}
	}

	TravelPhase = EWaypointTravelPhase::TraversingGraph;
	WaypointRouteIndex = bStandingOnAnchor ? 1 : 0;
	// 지금 확보한 건 출발 노드(인덱스 0)뿐이다 — 쥔 범위는 [WaypointRouteIndex-1, WaypointReservedUpToIndex].
	WaypointReservedUpToIndex = 0;
	SetState(EAgentState::Moving);
	TryOccupyCurrentHopAndMove();
	return true;
}

void AFactoryAgentBase::OnMoveFailedPermanently()
{
	// 버그 수정 — 이동 요청 자체가 계속 실패하면(레벨 지오메트리/NavMesh 문제 등) 웨이포인트 경로 상태가
	// 예약된 채로 영구히 남아 그 노드를 다른 로봇도 못 쓰게 될 수 있었다. 점유만 반납하고 자동 재시도는
	// 하지 않는다 — 목적지가 근본적으로 도달 불가능하면 재시도해도 똑같이 실패한다.
	AbandonAnyActiveWaypointRoute();

	// 버그 수정 — 대기실로 향하던 중 이동이 영구 실패하면 bIsHeadingToIdleZone이 true로 눌러붙어
	// TryHeadToIdleZone()이 이후 "이미 가는 중"이라고 착각해 조용히 무시하는 문제가 있었다.
	bIsHeadingToIdleZone = false;
}

void AFactoryAgentBase::RetryWaypointRoute()
{
	// 버그 수정 — PendingRetryTargetWaypoint가 nullptr인 게 이제 "마커 기준 동적 탐색" 유효 상태라
	// Target 포인터 유무가 아니라 이 플래그로 재시도 예약 여부를 판별한다.
	if (!bHasPendingWaypointRetry)
	{
		return;
	}
	bHasPendingWaypointRetry = false;

	TryRequestWaypointRoute(PendingRetryTargetWaypoint.Get(), PendingRetryFinalHopTarget);
}

bool AFactoryAgentBase::TryHandleWaypointRouteArrival()
{
	if (TravelPhase == EWaypointTravelPhase::None)
	{
		return false;
	}

	if (TravelPhase == EWaypointTravelPhase::FinalHop)
	{
		// 최종 홉까지 완료 — 그래프 이동 종료, 호출부(파생 클래스)가 평소처럼 처리하게 넘긴다.
		PendingWaypointRoute.Reset();
		WaypointRouteIndex = 0;
		TravelPhase = EWaypointTravelPhase::None;
		// 최종 홉을 실제로 완주했으므로 강제 재탐색 누적을 0으로 되돌린다(MaxFinalHopRerouteAttempts).
		FinalHopRerouteAttempts = 0;
		return false;
	}

	// TraversingGraph — WaypointRouteIndex는 방금 도착한 노드를 가리킨다.
	AFactoryNavWaypoint* ArrivedNode = PendingWaypointRoute[WaypointRouteIndex].Get();
	AFactoryAIController* AIController = Cast<AFactoryAIController>(GetController());

	const bool bReachedLastWaypoint = (WaypointRouteIndex >= PendingWaypointRoute.Num() - 1);

	// 버그 수정(사용자 지시, Waitbound) — 마지막 노드가 Waitbound면 통과 허가 전까지 예약을 반납하지 않고
	// 그 자리에서 대기한다(다른 로봇이 이 노드로 들어오지 못하게). 아래의 "도착 즉시 반납" 일반 규칙에서
	// 이 경우만 예외.
	if (bReachedLastWaypoint && ArrivedNode && ArrivedNode->HasAccessFlag(EWaypointAccess::Waitbound) && !CanProceedFromWaitbound())
	{
		bAwaitingWaitboundClearance = true;
		UE_LOG(LogFactoryDispatch, Log, TEXT("[Nav] %s Waitbound(%s) 대기 — 통과 조건 미충족, %.1f초 후 재확인"),
			*DisplayName, *ArrivedNode->GetName(), WaitboundRecheckIntervalSeconds);
		GetWorldTimerManager().SetTimer(WaitboundRecheckTimerHandle, this, &AFactoryAgentBase::RecheckWaitboundClearance, WaitboundRecheckIntervalSeconds, false);
		return true;
	}

	// 버그 수정(사용자 리포트, 2026-08-07) — 예전엔 방금 도착한 노드(ArrivedNode)를 여기서 즉시 반납했다.
	// 그러면 내가 물리적으로 올라서 있는 노드가 곧바로 비어, 마주 오는 로봇이 그걸 예약하고 진입한다
	// (WaypointReservedUpToIndex 주석의 swap conflict). 이제 반납 대상은 "직전 노드"이고, 방금 도착한
	// 노드는 다음 홉에 도착할 때까지 계속 쥔다.
	ReleaseWaypointReservations(WaypointRouteIndex - 1, WaypointRouteIndex - 1);

	if (bReachedLastWaypoint && bIsSteppingAside)
	{
		// 길 터주기 완료 — 여기는 원래 목적지가 아니라 "잠시 비켜선 자리"다. FinalHop으로 넘어가지 않고
		// 지금 서 있는 노드를 쥔 채(=TryRequestWaypointRoute가 출발 노드로 다시 잡는다) 원래 목표를
		// 다시 계획한다. 직전 노드(길목)는 위에서 이미 반납했으므로 상대가 지나갈 수 있다.
		bIsSteppingAside = false;
		AFactoryNavWaypoint* ResumeTarget = StepAsideResumeTarget.Get();
		const FVector ResumeFinalHopTarget = StepAsideResumeFinalHopTarget;
		UE_LOG(LogFactoryDispatch, Log, TEXT("[Nav] %s 길 터주기 완료 — 원래 목표로 경로 재계획"), *DisplayName);
		TryRequestWaypointRoute(ResumeTarget, ResumeFinalHopTarget);
		return true;
	}

	if (bReachedLastWaypoint)
	{
		// 그래프를 벗어나 마커로 향하므로 마지막 노드까지 전부 반납한다 — 마커 진입 순서는 Waitbound가 담당.
		ReleaseWaypointReservations(WaypointRouteIndex, WaypointReservedUpToIndex);
		UE_LOG(LogFactoryDispatch, Log, TEXT("[Nav] %s 그래프 마지막 노드 도착 — 최종 좌표(%s)로 짧은 직진 이동"),
			*DisplayName, *PendingFinalHopTarget.ToString());
		TravelPhase = EWaypointTravelPhase::FinalHop;
		if (AIController)
		{
			EmitMovementTrainingLog(PendingFinalHopTarget, nullptr);
			AIController->RequestMoveWithFilter(PendingFinalHopTarget, /*bPreciseArrival=*/true);
		}
		return true;
	}

	++WaypointRouteIndex;
	TryOccupyCurrentHopAndMove();
	return true;
}

void AFactoryAgentBase::TryOccupyCurrentHopAndMove()
{
	if (TravelPhase != EWaypointTravelPhase::TraversingGraph || !PendingWaypointRoute.IsValidIndex(WaypointRouteIndex))
	{
		bIsWaitingForNextHopReservation = false;
		return;
	}

	AFactoryNavWaypoint* TargetNode = PendingWaypointRoute[WaypointRouteIndex].Get();
	if (!TargetNode)
	{
		// 노드 자체가 유효하지 않으면(레벨 변경 등) 기다려도 소용없다 — 전체 재탐색만이 답이다.
		bIsWaitingForNextHopReservation = false;
		UE_LOG(LogFactoryDispatch, Warning, TEXT("[Nav] %s 다음 홉 노드가 유효하지 않음 — 현재 위치 기준 재탐색"), *DisplayName);
		AbandonWaypointRouteAndReroute();
		return;
	}

	// 룩어헤드(TryExtendLookaheadReservations)가 이미 이 홉을 확보해둔 경우 IsOccupiedBy(this)가 true라
	// 재예약 없이 곧장 이동한다 — 이게 바로 "도착 즉시 예약"의 지연을 없애는 지점이다.
	if (!TargetNode->IsOccupiedBy(this) && !TargetNode->TryReserve(this))
	{
		// 버그 수정(사용자 지시) — 예전엔 예약 실패 즉시 전체 재탐색을 했는데, 지금 막힌 이 노드 하나
		// 때문에 경로 전체를 처음부터 다시 짜면서 엉뚱하게 먼 후보로 빠질 수 있었다(실제 재현 — 60개
		// 노드 경로 중간에서 재탐색이 걸려 수 홉 전 노드로 되돌아감). 원래 계획했던 같은 노드를 그대로
		// 유지한 채 이 자리에서 기다렸다가 같은 노드 예약만 다시 시도한다 — 대개 점유는 금방 풀린다.
		// 타임아웃 없이 무기한 대기(Tick의 BlockedTimer 안전망은 아래 플래그로 이 대기를 건드리지 않음).
		// 버그 수정(사용자 리포트, 2026-08-07 — 5대 교착) — 이 대기가 타임아웃 없이 무한 반복이었고
		// Tick의 정지 감지 안전망도 이 플래그를 제외해서, 순환 대기가 성립하면 영구 교착이었다.
		// 일정 시간을 넘기면 같은 노드를 고집하지 않고 경로 전체를 다시 짠다.
		NextHopWaitAccumulatedSeconds += WaypointRetryIntervalSeconds;

		// 순환 대기 즉시 해소 — 이 플래그를 먼저 세워야 상대가 내 대기 상태를 관측할 수 있다
		// (GetAwaitedWaypoint가 이 플래그를 본다). 아래 타임아웃은 순환이 아닌 정체(상대가 다른 이유로
		// 오래 멈춰 있는 등)에 대한 대비책으로 남는다.
		bIsWaitingForNextHopReservation = true;

		TArray<AFactoryAgentBase*> DeadlockCycle;
		if (TryDetectReservationDeadlock(DeadlockCycle))
		{
			// 사슬 전원이 동일한 순환 집합을 보므로 같은 답이 나온다 — 정확히 한 대만 양보한다.
			AFactoryAgentBase* Yielder = DeadlockCycle[0];
			for (AFactoryAgentBase* Member : DeadlockCycle)
			{
				if (Member && GetTypeHash(Member->AgentID) < GetTypeHash(Yielder->AgentID))
				{
					Yielder = Member;
				}
			}

			const float Now = GetWorld() ? GetWorld()->GetTimeSeconds() : 0.f;
			if (Yielder == this && Now - LastDeadlockYieldWorldTime >= DeadlockYieldCooldownSeconds)
			{
				// 쿨다운 없이 두면 우회로가 구조적으로 없는 외길에서 매 초 재탐색만 반복한다.
				LastDeadlockYieldWorldTime = Now;
				bIsWaitingForNextHopReservation = false;
				YieldForReservationDeadlock(DeadlockCycle, TargetNode);
				return;
			}
			// 내가 양보 대상이 아니거나 쿨다운 중이면 그대로 기다린다 — 양보한 쪽이 비켜나면 풀리고,
			// 끝내 안 풀리면 아래 NextHopWaitTimeoutSeconds 타임아웃이 받는다.
		}

		if (NextHopWaitAccumulatedSeconds >= NextHopWaitTimeoutSeconds)
		{
			UE_LOG(LogFactoryDispatch, Warning,
				TEXT("[Nav] %s 다음 홉(%s) 예약 대기 %.1f초 초과(점유자=%s) — 순환 대기로 보고 경로 재탐색"),
				*DisplayName, *TargetNode->GetName(), NextHopWaitAccumulatedSeconds,
				*TargetNode->GetOccupantName());
			NextHopWaitAccumulatedSeconds = 0.f;
			bIsWaitingForNextHopReservation = false;
			AbandonWaypointRouteAndReroute();
			return;
		}

		UE_LOG(LogFactoryDispatch, Log, TEXT("[Nav] %s 다음 홉(%s) 예약 실패(경합, 점유자=%s, 대기 %.1f/%.1f초) — 같은 목표로 %.1f초 후 재시도"),
			*DisplayName, *TargetNode->GetName(), *TargetNode->GetOccupantName(),
			NextHopWaitAccumulatedSeconds, NextHopWaitTimeoutSeconds, WaypointRetryIntervalSeconds);
		GetWorldTimerManager().SetTimer(NextHopRetryTimerHandle, this, &AFactoryAgentBase::TryOccupyCurrentHopAndMove, WaypointRetryIntervalSeconds, false);
		return;
	}

	bIsWaitingForNextHopReservation = false;
	NextHopWaitAccumulatedSeconds = 0.f;
	WaypointReservedUpToIndex = FMath::Max(WaypointReservedUpToIndex, WaypointRouteIndex);
	UE_LOG(LogFactoryDispatch, Log, TEXT("[Nav] %s 다음 홉(%d/%d) %s로 이동"),
		*DisplayName, WaypointRouteIndex, PendingWaypointRoute.Num() - 1, *TargetNode->GetName());
	if (AFactoryAIController* AIController = Cast<AFactoryAIController>(GetController()))
	{
		EmitMovementTrainingLog(TargetNode->GetActorLocation(), TargetNode);
		AIController->RequestMoveWithFilter(TargetNode->GetActorLocation());
	}

	// 룩어헤드 프론티어를 계속 앞으로 확장(비차단) — 지금 이동은 이미 확보된 홉으로 시작했으므로 여기서
	// 실패해도 지장 없다.
	TryExtendLookaheadReservations();
}

void AFactoryAgentBase::TryExtendLookaheadReservations()
{
	if (TravelPhase != EWaypointTravelPhase::TraversingGraph)
	{
		return;
	}

	GetWorldTimerManager().ClearTimer(LookaheadReservationTimerHandle);

	const int32 TargetMaxIndex = FMath::Min(WaypointRouteIndex + FMath::Max(WaypointLookaheadHopCount, 1) - 1, PendingWaypointRoute.Num() - 1);
	while (WaypointReservedUpToIndex < TargetMaxIndex)
	{
		const int32 NextIndex = WaypointReservedUpToIndex + 1;
		AFactoryNavWaypoint* Node = PendingWaypointRoute.IsValidIndex(NextIndex) ? PendingWaypointRoute[NextIndex].Get() : nullptr;
		if (!Node || !Node->TryReserve(this))
		{
			// 지금 당장은 더 못 늘림 — 나중에 다시 시도한다. 이동 자체는 이미 확보된 홉(WaypointRouteIndex)
			// 기준으로 계속 진행 중이라 이 실패가 이동을 막지 않는다.
			GetWorldTimerManager().SetTimer(LookaheadReservationTimerHandle, this, &AFactoryAgentBase::TryExtendLookaheadReservations, WaypointRetryIntervalSeconds, false);
			return;
		}
		WaypointReservedUpToIndex = NextIndex;
	}
}

void AFactoryAgentBase::TryEarlyAdvanceGraphHop()
{
	// 조기 전환은 "평소처럼 이동 중"인 경우로만 한정 — Waitbound 대기/다음 홉 재시도 대기/제자리 회전 중은
	// 각자 자체 재확인 루프가 있어 여기서 끼어들면 그 루프가 지키려던 상태가 깨진다.
	if (TravelPhase != EWaypointTravelPhase::TraversingGraph || CurrentState != EAgentState::Moving ||
		bAwaitingWaitboundClearance || bIsWaitingForNextHopReservation || bIsTurningInPlace)
	{
		return;
	}

	// 다음 홉이 그래프 마지막 노드가 되는 전환은 대상에서 제외한다 — 그 전환은 Waitbound 게이팅/FinalHop
	// 정밀 좌표 전환과 얽혀있어(짝 로봇 대기 판정 등) 반드시 실제 도착 시점에 처리해야 한다.
	if (WaypointRouteIndex >= PendingWaypointRoute.Num() - 2)
	{
		return;
	}

	AFactoryNavWaypoint* CurrentNode = PendingWaypointRoute[WaypointRouteIndex].Get();
	AFactoryNavWaypoint* NextNode = PendingWaypointRoute[WaypointRouteIndex + 1].Get();
	if (!CurrentNode || !NextNode || !NextNode->IsOccupiedBy(this))
	{
		// 다음 홉이 아직 룩어헤드로 확보되지 않았으면(경합 등) 조기 전환하지 않고 자연 도착(도착 콜백)에 맡긴다.
		return;
	}

	// 버그 수정(사용자 지시) — WaypointEarlyAdvanceDistance를 격자 최소 간격(짧은 곳은 100유닛)보다 크게
	// 잡으면, 지금 밟고 있는 간선(이전 홉→현재 홉) 자체가 그 값보다 짧은 구간에서는 이 홉으로 이동을
	// 시작하자마자(실제로는 거의 이동하지 않은 채로) 조기 전환 조건이 곧장 충족돼 여러 홉을 한 틱 안에
	// 연쇄로 건너뛸 수 있다 — 코너를 씹고 먼 홉으로 사실상 대각선 직행하는 회귀(웨이포인트 그래프가
	// 애초에 막으려던 문제와 정반대 방향, `08_Navigation.md` §8-B 참고). 지금 밟는 간선 길이가
	// WaypointEarlyAdvanceDistance보다 길 때만 조기 전환을 허용한다 — 값을 크게 올려도 짧은 구간은
	// 영향받지 않고 그 값보다 긴 구간(주로 긴 직선 통로)에서만 적용된다.
	const AFactoryNavWaypoint* PreviousNode = PendingWaypointRoute.IsValidIndex(WaypointRouteIndex - 1)
		? PendingWaypointRoute[WaypointRouteIndex - 1].Get()
		: nullptr;
	if (!PreviousNode || FVector::Dist(PreviousNode->GetActorLocation(), CurrentNode->GetActorLocation()) <= WaypointEarlyAdvanceDistance)
	{
		return;
	}

	if (FVector::DistSquared(GetActorLocation(), CurrentNode->GetActorLocation()) > FMath::Square(WaypointEarlyAdvanceDistance))
	{
		return;
	}

	// 버그 수정(사용자 리포트, 2026-08-07) — 예전엔 여기서 CurrentNode를 반납했다. 조기 전환은 아직
	// CurrentNode에 도달하기도 전(WaypointEarlyAdvanceDistance 이내)에 걸리므로, 로봇이 그 노드 바로 앞에
	// 있는데 장부상으로는 비어 있는 시간이 생겼다. 트레일링 예약 규칙대로 직전 노드만 반납하고
	// CurrentNode는 계속 쥔 채 다음 홉으로 넘어간다.
	ReleaseWaypointReservations(WaypointRouteIndex - 1, WaypointRouteIndex - 1);
	++WaypointRouteIndex;
	UE_LOG(LogFactoryDispatch, Verbose, TEXT("[Nav] %s 조기 전환 — %s 통과 전 다음 홉 %s로 선행 이동"),
		*DisplayName, *CurrentNode->GetName(), *NextNode->GetName());
	TryOccupyCurrentHopAndMove();
}

void AFactoryAgentBase::RecheckWaitboundClearance()
{
	// AbandonAnyActiveWaypointRoute가 그 사이 경로를 정리했으면(플래그도 같이 초기화됨) 여기서 조용히 끝낸다.
	if (!bAwaitingWaitboundClearance)
	{
		return;
	}

	if (!CanProceedFromWaitbound())
	{
		GetWorldTimerManager().SetTimer(WaitboundRecheckTimerHandle, this, &AFactoryAgentBase::RecheckWaitboundClearance, WaitboundRecheckIntervalSeconds, false);
		return;
	}

	bAwaitingWaitboundClearance = false;

	if (!PendingWaypointRoute.IsValidIndex(WaypointRouteIndex))
	{
		return;
	}

	// 트레일링 예약 — Waitbound 노드에 도착했을 때 직전 노드 반납을 하지 않고 대기에 들어갔으므로
	// (TryHandleWaypointRouteArrival이 Waitbound 분기에서 먼저 return한다), 여기서 둘 다 반납한다.
	ReleaseWaypointReservations(WaypointRouteIndex - 1, WaypointReservedUpToIndex);

	AFactoryAIController* AIController = Cast<AFactoryAIController>(GetController());
	UE_LOG(LogFactoryDispatch, Log, TEXT("[Nav] %s Waitbound 통과 허가 — 최종 좌표(%s)로 짧은 직진 이동"),
		*DisplayName, *PendingFinalHopTarget.ToString());
	TravelPhase = EWaypointTravelPhase::FinalHop;
	if (AIController)
	{
		EmitMovementTrainingLog(PendingFinalHopTarget, nullptr);
		AIController->RequestMoveWithFilter(PendingFinalHopTarget, /*bPreciseArrival=*/true);
	}
}

void AFactoryAgentBase::AbandonWaypointRouteAndReroute()
{
	if (TravelPhase == EWaypointTravelPhase::None)
	{
		return;
	}

	// 버그 수정(사용자 요청) — 기존엔 TraversingGraph(그래프 구간)에서만 동작했다. FinalHop(그래프를
	// 벗어난 마지막 접근) 중 정적 지오메트리 등에 막히는 경우는 두 안전 트레이스 모두 감지를 못 해
	// Pause조차 안 걸리므로, Tick의 BlockedTimer 기반 강제 재탐색이 유일한 복구 수단이 되도록 FinalHop도
	// 처리 대상에 포함한다.
	const bool bWasFinalHop = (TravelPhase == EWaypointTravelPhase::FinalHop);
	UE_LOG(LogFactoryDispatch, Log, TEXT("[Nav] %s 경로 포기(%s) — 재탐색"),
		*DisplayName, bWasFinalHop ? TEXT("FinalHop") : TEXT("그래프 구간"));

	// 길 터주기 중이면 지금 경로의 끝은 "비켜설 자리"라 그걸 목표로 삼으면 안 된다 — 원래 목표로 되돌린다.
	AFactoryNavWaypoint* FinalTargetWaypoint = bIsSteppingAside
		? StepAsideResumeTarget.Get()
		: ((!bWasFinalHop && PendingWaypointRoute.Num() > 0) ? PendingWaypointRoute.Last().Get() : nullptr);
	const FVector FinalHopTarget = bIsSteppingAside ? StepAsideResumeFinalHopTarget : PendingFinalHopTarget;

	// 버그 수정(사용자 리포트, 2026-08-06) — FinalHop 재탐색은 대부분 "이미 목표 웨이포인트 위"로 판정돼
	// 같은 좌표로 같은 이동을 다시 거는 no-op가 된다. 목표 지점이 물리적으로 도달 불가능한 경우(작업 거리가
	// 짧아 선반 안쪽에 찍히는 등) 이 루프가 영원히 돌면서, 매번 새 MoveTo를 걸어 엔진 블록 감지 카운터까지
	// 리셋해버려 이동 실패로도 승격되지 못했다(실측 72초 무한 반복). 몇 번 시도해도 안 되면 재탐색을
	// 포기하고 이동 실패로 넘겨 배정을 반납·재큐잉시킨다 — 최소한 이 에이전트는 다른 일을 계속한다.
	if (bWasFinalHop && ++FinalHopRerouteAttempts >= MaxFinalHopRerouteAttempts)
	{
		UE_LOG(LogFactoryDispatch, Error,
			TEXT("[Nav] %s 최종 홉(%s) 재탐색 %d회 실패 — 도달 불가로 판단하고 이동 실패 처리. 작업 거리/레벨 배치 점검 필요"),
			*DisplayName, *FinalHopTarget.ToString(), FinalHopRerouteAttempts);
		FinalHopRerouteAttempts = 0;
		AbandonAnyActiveWaypointRoute();
		OnMoveFailedPermanently();
		return;
	}

	AbandonAnyActiveWaypointRoute();

	if (bWasFinalHop)
	{
		// 그래프 마지막 노드 참조는 이미 반납되어 없으므로(FinalHop 진입 시점에 반납됨), 마커 좌표
		// 기준으로 처음부터 동적 재탐색한다(TryRequestWaypointRoute(nullptr, ...)와 동일 패턴).
		TryRequestWaypointRoute(nullptr, FinalHopTarget);
	}
	else if (FinalTargetWaypoint)
	{
		TryRequestWaypointRoute(FinalTargetWaypoint, FinalHopTarget);
	}
}

bool AFactoryAgentBase::TryHandleIdleZoneArrival()
{
	if (!bIsHeadingToIdleZone)
	{
		return false;
	}

	bIsHeadingToIdleZone = false;
	SetState(EAgentState::Idle);

	// 버그 수정 — 예전엔 TryHeadToIdleZone(출발 시점)에서 바로 파킹 등록(SlotOccupancy/bIsParkedInIdleZone)을
	// 해버려서, 대기실에 도착하기도 전에 RestDecay(패시브 감쇠)와 개별 QuickCheck 판정(OnAgentBecameIdle)이
	// 적용되고 있었다. 실제 도착 시점인 여기서만 등록하도록 이동.
	if (AIdleWaitingZone* Zone = HomeIdleZone.Get())
	{
		Zone->MarkSlotOccupied(this, HomeSlotIndex);
	}

	// 버그 수정 — OnAssignmentExhausted/OnTaskCompleted/ResumeAfterRepair는 Idle 전환 직후 전부
	// TryDispatchIdleAgents를 호출해 대기 중인 작업을 재점검하는데, 여기(대기실 실제 도착)만 빠져 있었다.
	// 그래서 미배정 작업이 있어도 마침 이 로봇이 그 시점에 Idle이 아니었다면(이동 중이었다면) 이후 도착해도
	// 아무도 다시 확인하지 않아 작업이 영구 미아가 됐다(로봇 수 대비 작업이 많을 때 특히 잘 드러남).
	if (UWorld* World = GetWorld())
	{
		if (UOutboundDispatchSubsystem* Dispatch = World->GetSubsystem<UOutboundDispatchSubsystem>())
		{
			Dispatch->TryDispatchIdleAgents();
		}
	}

	return true;
}

void AFactoryAgentBase::LeaveIdleZoneIfParked()
{
	if (AIdleWaitingZone* Zone = HomeIdleZone.Get())
	{
		Zone->ReleaseSlot(this);
	}

	bIsHeadingToIdleZone = false;
}

FStateSnapshot AFactoryAgentBase::ToSnapshot() const
{
	FStateSnapshot Snapshot;
	Snapshot.Timestamp = FDateTime::UtcNow();
	Snapshot.ActorID = AgentID;
	Snapshot.ActorType = AgentType;
	Snapshot.CurrentState = CurrentState;
	Snapshot.Location = GetActorLocation();
	Snapshot.Rotation = GetActorRotation();
	Snapshot.Velocity = GetVelocity();
	Snapshot.DisplayName = DisplayName;
	return Snapshot;
}

void AFactoryAgentBase::GetLifetimeReplicatedProps(TArray<FLifetimeProperty>& OutLifetimeProps) const
{
	Super::GetLifetimeReplicatedProps(OutLifetimeProps);

	DOREPLIFETIME(AFactoryAgentBase, AgentID);
	DOREPLIFETIME(AFactoryAgentBase, CurrentState);
	DOREPLIFETIME(AFactoryAgentBase, DisplayName);
}

void AFactoryAgentBase::OnRep_DisplayName()
{
#if WITH_EDITOR
	// 아웃라이너 표시 이름을 로그와 동일하게 맞춘다(에디터 전용 API — 패키징 빌드엔 영향 없음).
	if (!DisplayName.IsEmpty())
	{
		SetActorLabel(DisplayName);
	}
#endif
}

void AFactoryAgentBase::OnRep_CurrentState()
{
	// 하위 클래스에서 상태 전환 시각/애니메이션 반응을 위해 오버라이드 가능 — 오버라이드 시 반드시
	// Super::OnRep_CurrentState()를 호출해야 아래 리플레이 스냅샷/학습 로그 발행이 유지된다(SetState가
	// 서버에서 명시 호출, 클라이언트에서는 리플리케이션이 값이 실제로 바뀔 때만 자동 호출 — 상태 변화
	// 시점에만 발행되는 이벤트 기반 지점으로 쓰기에 정확히 들어맞는다).
	PublishReplaySnapshot();
	EmitTrainingLogEntry(BuildTrainingLogEntry());
}

void AFactoryAgentBase::PublishReplaySnapshot() const
{
	UGameInstance* GI = GetGameInstance();
	UFactoryEventBusSubsystem* EventBus = GI ? GI->GetSubsystem<UFactoryEventBusSubsystem>() : nullptr;
	if (!EventBus)
	{
		return;
	}

	EventBus->PublishSnapshot(ToSnapshot());
}

FTrainingLogEntry AFactoryAgentBase::BuildTrainingLogEntry() const
{
	FTrainingLogEntry Entry;
	Entry.Timestamp = FDateTime::UtcNow();
	Entry.ActorID = AgentID;
	Entry.ActorType = AgentType;
	Entry.CurrentState = CurrentState;
	Entry.Location = GetActorLocation();

	Entry.bIsCarryingItem = TryGetCarriedItemType(Entry.CarriedItemType);
	Entry.RepairProgress = GetRepairComponent() ? GetRepairComponent()->RepairProgress : 0.f;
	Entry.CurrentAssignmentID = GetCurrentAssignmentID();
	Entry.OperationCount = GetOperationCount();
	Entry.bIsPlayerControlled = IsPlayerControlled();

	return Entry;
}

void AFactoryAgentBase::EmitTrainingLogEntry(const FTrainingLogEntry& Entry) const
{
	UGameInstance* GI = GetGameInstance();
	UFactoryEventBusSubsystem* EventBus = GI ? GI->GetSubsystem<UFactoryEventBusSubsystem>() : nullptr;
	if (!EventBus)
	{
		return;
	}

	EventBus->PublishTrainingLogEntry(Entry);
}

void AFactoryAgentBase::EmitMovementTrainingLog(const FVector& Destination, const AFactoryNavWaypoint* Waypoint) const
{
	FTrainingLogEntry Entry = BuildTrainingLogEntry();
	Entry.MoveDestination = Destination;
	Entry.SelectedWaypointName = Waypoint ? Waypoint->GetFName() : NAME_None;
	EmitTrainingLogEntry(Entry);
}

void AFactoryAgentBase::RunSafetyTraceCheck()
{
	if (CurrentState != EAgentState::Moving && CurrentState != EAgentState::Pause)
	{
		return;
	}

	AFactoryAIController* AIController = Cast<AFactoryAIController>(GetController());
	if (!AIController)
	{
		return;
	}

	if (TravelPhase == EWaypointTravelPhase::FinalHop)
	{
		RunFinalHopAreaTraceCheck(AIController);
	}
	else
	{
		RunGraphSegmentTraceCheck(AIController);
	}
}

void AFactoryAgentBase::DrawSafetyTraceDebug(const FVector& Start, const FVector& End, bool bHit, const FVector& ImpactPoint) const
{
	if (!bShowSafetyTraceDebug)
	{
		return;
	}

	UWorld* World = GetWorld();
	if (!World)
	{
		return;
	}

	// 다음 검사 때 새로 그려지므로 수명은 검사 주기보다 아주 조금만 길게 잡는다(깜빡임 방지).
	const float Lifetime = SafetyTraceIntervalSeconds * 1.1f;
	const FColor Color = bHit ? FColor::Red : FColor::Green;

	if (SafetyTraceRadius > 0.f)
	{
		// 실제 판정이 구체 스윕이므로 선만 그리면 폭이 안 보인다 — 양 끝에 반경 구체를 같이 찍는다.
		DrawDebugSphere(World, Start, SafetyTraceRadius, 8, Color, false, Lifetime);
		DrawDebugSphere(World, End, SafetyTraceRadius, 8, Color, false, Lifetime);
	}
	DrawDebugLine(World, Start, End, Color, false, Lifetime, 0, 2.f);

	if (bHit)
	{
		DrawDebugPoint(World, ImpactPoint, 12.f, FColor::Yellow, false, Lifetime);
	}
}

void AFactoryAgentBase::RunGraphSegmentTraceCheck(AFactoryAIController* AIController)
{
	UWorld* World = GetWorld();
	if (!World)
	{
		return;
	}

	FCollisionQueryParams Params;
	Params.AddIgnoredActor(this);
	// 버그 수정(사용자 리포트, 2026-08-07) — 예전엔 트립 짝을 무조건 무시 목록에 넣어, 아틀라스가 자기 짝
	// 배송로봇과 맵 어디서 마주쳐도 감지하지 못했다("배송로봇을 대상으로 세이프티가 동작하지 않는다").
	// 면제가 원래 막으려던 건 "작업 지점에 먼저 도착해 서 있는 짝을 장애물로 오인해 접근을 포기하는 것"이라,
	// 정지해 있는 짝에만 필요하다. 움직이는 짝은 그냥 교통이므로 다른 로봇과 똑같이 감지한다.
	AFactoryAgentBase* TripPartner = GetTraceExemptAgent();
	if (TripPartner && TripPartner->CurrentState != EAgentState::Moving)
	{
		Params.AddIgnoredActor(TripPartner);
	}

	AFactoryAgentBase* DetectedAgent = nullptr;
	float DetectedDistance = TNumericLimits<float>::Max();

	auto ConsiderHit = [&DetectedAgent, &DetectedDistance](const FHitResult& Hit)
	{
		if (Hit.Distance >= DetectedDistance)
		{
			return;
		}
		if (AFactoryAgentBase* HitAgent = Cast<AFactoryAgentBase>(Hit.GetActor()))
		{
			DetectedAgent = HitAgent;
			DetectedDistance = Hit.Distance;
		}
	};

	// 버그 수정(사용자 리포트, 2026-08-07) — 두께 없는 라인트레이스는 옆으로 조금만 어긋난 상대를 그대로
	// 관통했다. SafetyTraceRadius의 구체를 쓸어 로봇 폭을 반영한다(0이면 예전 라인트레이스와 동일).
	const FCollisionShape TraceShape = FCollisionShape::MakeSphere(SafetyTraceRadius);
	auto RunOneTrace = [this, World, &Params, &TraceShape, &ConsiderHit](const FVector& Start, const FVector& End)
	{
		FHitResult Hit;
		const bool bHit = (SafetyTraceRadius > 0.f)
			? World->SweepSingleByChannel(Hit, Start, End, FQuat::Identity, ECC_Pawn, TraceShape, Params)
			: World->LineTraceSingleByChannel(Hit, Start, End, ECC_Pawn, Params);
		if (bHit)
		{
			ConsiderHit(Hit);
		}
		DrawSafetyTraceDebug(Start, End, bHit, Hit.ImpactPoint);
	};

	// 마커가 하나도 안 배치돼 있으면(과도기) 이동/정면 벡터 기준 1방향으로 대체.
	if (SafetyTraceMarkers.Num() == 0)
	{
		FVector Direction = GetVelocity();
		if (!Direction.Normalize())
		{
			Direction = GetActorForwardVector();
		}

		const FVector Start = GetActorLocation();
		RunOneTrace(Start, Start + Direction * SafeDistanceUnits);
	}
	else
	{
		// 버그 수정 — 마커별로 첫 히트에서 break하면 "먼저 검사한 마커가 우연히 잡은 대상"이 채택될 수
		// 있었다. 모든 마커를 다 검사해서 전체에서 가장 가까운 대상을 채택한다(길이도 최장 변보다
		// 길어서 한 트레이스에도 여러 후보가 잡힐 수 있음).
		for (const TObjectPtr<USafetyTraceMarkerComponent>& Marker : SafetyTraceMarkers)
		{
			if (!Marker)
			{
				continue;
			}

			const FVector Start = Marker->GetComponentLocation();
			RunOneTrace(Start, Start + Marker->GetForwardVector() * SafeDistanceUnits);
		}
	}

	if (!DetectedAgent)
	{
		if (CurrentState == EAgentState::Pause)
		{
			ResumeFromPause(AIController, TEXT("감지 대상 없음"));
		}
		return;
	}

	PublishSafetyDetectionEvent(DetectedAgent, DetectedDistance);

	if (DetectedAgent->CurrentState == EAgentState::Broken)
	{
		// 고장은 곧 안 풀린다 — 기다리지 않고 즉시 재탐색(Abandon 내부에서 새 이동 요청이
		// 지금 진행 중이던 이동을 대체하므로 별도 Resume이 필요 없다).
		UE_CLOG(bLogSafetyTrace, LogFactoryDispatch, Log, TEXT("[Safety] %s가 %.0f 거리에서 고장난 %s 감지 — 즉시 재탐색"),
			*DisplayName, DetectedDistance, *DetectedAgent->DisplayName);
		PauseAccumulatedSeconds = 0.f;
		AbandonWaypointRouteAndReroute();
		return;
	}

	// 버그 수정(사용자 리포트, 2026-08-07) — 예전엔 "나와 다른 EActorType이 Moving이면 Pause 없이 즉시
	// 재탐색"하는 분기가 따로 있었다. AbandonWaypointRouteAndReroute는 정지 없이 곧장 새 MoveTo를 걸기
	// 때문에, 겉보기엔 감지 자체를 안 한 것과 구분되지 않았다(아틀라스가 배송로봇 앞에서 안 멈추는 증상).
	// 이제 타입을 가리지 않고 아래 공통 판정을 탄다 — 일단 Pause로 멈추고, PauseRerouteTimeoutSeconds를
	// 넘겨도 안 풀리면 EnterOrMaintainPause가 그때 재탐색으로 승격시킨다.

	// 버그 수정 — 상대도 Moving이면 상대 쪽에서도 동시에 나를 감지해 똑같이 Pause를 걸 수 있다.
	// 둘 다 양보하면 서로가 서로를 풀어주길 기다리는 영구 교착 상태가 된다. AgentID를 결정론적
	// 우선순위로 써서 한쪽만 양보하게 한다.
	// 버그 수정(2026-08-07) — 이 우선순위를 상대가 Moving이기만 하면 적용했더니, 상대가 나를 못 보는
	// 상황(내가 뒤따라가는 중 — 상대의 전방 트레이스에는 내가 안 잡힌다)에서도 발동해 우선순위가 높은
	// 쪽이 앞차를 그대로 들이받았다. 상호 감지가 성립하는 정면 교차(서로의 정면 벡터가 반대)일 때만
	// 우선순위로 가르고, 같은 방향으로 가는 중이면(추종) 뒤차가 항상 양보한다.
	const bool bHeadOn = FVector::DotProduct(GetActorForwardVector(), DetectedAgent->GetActorForwardVector()) < 0.f;
	if (DetectedAgent->CurrentState == EAgentState::Moving && bHeadOn && GetTypeHash(AgentID) > GetTypeHash(DetectedAgent->AgentID))
	{
		if (CurrentState == EAgentState::Pause)
		{
			ResumeFromPause(AIController, TEXT("상호 교착 우선순위"));
		}
		return;
	}

	EnterOrMaintainPause(AIController, DetectedAgent, DetectedDistance);
}

void AFactoryAgentBase::EnterOrMaintainPause(AFactoryAIController* AIController, const AFactoryAgentBase* DetectedAgent, float Distance)
{
	if (CurrentState != EAgentState::Pause)
	{
		UE_CLOG(bLogSafetyTrace, LogFactoryDispatch, Log, TEXT("[Safety] %s가 %.0f 거리에서 %s(상태=%s) 감지 — Pause 전환"),
			*DisplayName, Distance, *DetectedAgent->DisplayName, *UEnum::GetValueAsString(DetectedAgent->CurrentState));
		SetState(EAgentState::Pause);
		PauseAccumulatedSeconds = 0.f;
		if (UPathFollowingComponent* PathFollowing = AIController->GetPathFollowingComponent())
		{
			PathFollowing->PauseMove();
		}
		return;
	}

	// 버그 수정(사용자 지시) — Pause가 길어지면(체인으로 여러 대가 순차적으로 발이 묶이는 등) 원인을
	// 가리지 않고 그래프 구간 한정으로 재탐색을 시도한다. FinalHop 중 걸린 Pause는 여기 안 들어온다
	// (AbandonWaypointRouteAndReroute가 TraversingGraph 전용이라 자동으로 no-op).
	PauseAccumulatedSeconds += SafetyTraceIntervalSeconds;
	if (PauseAccumulatedSeconds >= PauseRerouteTimeoutSeconds)
	{
		// 이 한 줄만 Warning으로 남긴다 — 초당 여러 번 도는 감지 로그와 달리 "Pause가 임계치를 넘겨
		// 재탐색으로 승격됐다"는 드물게 발생하는 사건이고, 정체 원인을 추적할 때 반드시 필요하다.
		UE_LOG(LogFactoryDispatch, Warning, TEXT("[Safety] %s Pause %.1f초 지속 — 재탐색 시도"), *DisplayName, PauseAccumulatedSeconds);
		PauseAccumulatedSeconds = 0.f;
		AbandonWaypointRouteAndReroute();
	}
}

void AFactoryAgentBase::ResumeFromPause(AFactoryAIController* AIController, const TCHAR* Reason)
{
	if (CurrentState == EAgentState::Pause)
	{
		UE_CLOG(bLogSafetyTrace, LogFactoryDispatch, Log, TEXT("[Safety] %s Pause 해제(%s) — 이동 재개"), *DisplayName, Reason);
		SetState(EAgentState::Moving);
	}
	PauseAccumulatedSeconds = 0.f;
	if (UPathFollowingComponent* PathFollowing = AIController->GetPathFollowingComponent())
	{
		PathFollowing->ResumeMove();
	}
}

void AFactoryAgentBase::RunFinalHopAreaTraceCheck(AFactoryAIController* AIController)
{
	UWorld* World = GetWorld();
	if (!World)
	{
		return;
	}

	FCollisionQueryParams Params;
	Params.AddIgnoredActor(this);
	AFactoryAgentBase* TripPartner = GetTraceExemptAgent();
	if (TripPartner)
	{
		Params.AddIgnoredActor(TripPartner);
	}

	const FVector Start = GetActorLocation();

	FVector Direction = GetVelocity();
	if (!Direction.Normalize())
	{
		// 버그 수정(사용자 지시) — 도착 후 제자리에서 돌아나가는 구간은 속도가 0이라 forward 벡터로
		// 대체됐는데, 회전이 진행되는 동안 forward가 계속 바뀌면서 트레이스 박스가 옆칸을 훑고 지나가며
		// 오탐을 냈다. 목표 지점 방향으로 고정해 회전 중에도 트레이스가 실제 진행 경로만 보게 한다.
		Direction = (PendingFinalHopTarget - Start);
		if (!Direction.Normalize())
		{
			Direction = GetActorForwardVector();
		}
	}

	const FVector BoxCenter = Start + Direction * (FinalHopTraceDistance * 0.5f);
	const FQuat BoxRotation = Direction.ToOrientationQuat();
	const FCollisionShape Box = FCollisionShape::MakeBox(FVector(FinalHopTraceDistance * 0.5f, FinalHopTraceHalfWidth, 50.f));

	TArray<FOverlapResult> Overlaps;
	World->OverlapMultiByChannel(Overlaps, BoxCenter, BoxRotation, ECC_Pawn, Box, Params);

	// 사용자 요청(2026-08-07) — 그래프 구간의 선 트레이스와 달리 여기는 박스라 별도로 그린다.
	if (bShowSafetyTraceDebug)
	{
		DrawDebugBox(World, BoxCenter, Box.GetExtent(), BoxRotation,
			Overlaps.Num() > 0 ? FColor::Red : FColor::Green, false, SafetyTraceIntervalSeconds * 1.1f, 0, 2.f);
	}

	AFactoryAgentBase* DetectedAgent = nullptr;
	float BestDistSq = TNumericLimits<float>::Max();
	for (const FOverlapResult& Overlap : Overlaps)
	{
		if (AFactoryAgentBase* HitAgent = Cast<AFactoryAgentBase>(Overlap.GetActor()))
		{
			const float DistSq = FVector::DistSquared(Start, HitAgent->GetActorLocation());
			if (DistSq < BestDistSq)
			{
				BestDistSq = DistSq;
				DetectedAgent = HitAgent;
			}
		}
	}

	if (!DetectedAgent)
	{
		if (CurrentState == EAgentState::Pause)
		{
			ResumeFromPause(AIController, TEXT("FinalHop 정면 클리어"));
		}
		return;
	}

	PublishSafetyDetectionEvent(DetectedAgent, FMath::Sqrt(BestDistSq));

	// 버그 수정(사용자 지시) — Broken은 선반 접근이면 다른 칸 재할당이 대기보다 합리적일 수 있다(선반은
	// 칸이 여러 개, 정비 중인 NPC가 하필 인접 칸 접근을 막는 경우). 재할당에 성공했으면(true) 이 아래
	// 일반 Pause는 건너뛴다 — 이미 배정을 놓고 새 배정으로 넘어갔으므로 Pause 걸 대상 자체가 없다.
	if (DetectedAgent->CurrentState == EAgentState::Broken && TryHandleFinalHopBrokenBlock(DetectedAgent))
	{
		return;
	}

	// 버그 수정(사용자 지시) — FinalHop은 접근 각도를 바꿀 여지가 거의 없는 짧은 구간이라 그래프
	// 구간과 달리 타입 구분 없이 무조건 Pause만 한다(새 목적지 탐색 없음).
	if (CurrentState != EAgentState::Pause)
	{
		UE_CLOG(bLogSafetyTrace, LogFactoryDispatch, Log, TEXT("[Safety] %s FinalHop 정면에서 %s(상태=%s) 감지 — Pause 전환"),
			*DisplayName, *DetectedAgent->DisplayName, *UEnum::GetValueAsString(DetectedAgent->CurrentState));
		SetState(EAgentState::Pause);
		if (UPathFollowingComponent* PathFollowing = AIController->GetPathFollowingComponent())
		{
			PathFollowing->PauseMove();
		}
	}
}

void AFactoryAgentBase::PublishSafetyDetectionEvent(const AFactoryAgentBase* DetectedAgent, float Distance) const
{
	if (!DetectedAgent)
	{
		return;
	}

	UGameInstance* GI = GetGameInstance();
	UFactoryEventBusSubsystem* EventBus = GI ? GI->GetSubsystem<UFactoryEventBusSubsystem>() : nullptr;
	if (!EventBus)
	{
		return;
	}

	FAnomalyEvent Event;
	Event.Timestamp = FDateTime::UtcNow();
	Event.LogID = FGuid::NewGuid();
	Event.Severity = EEventSeverity::Warning;
	Event.ActorID = AgentID;
	Event.ActorType = AgentType;
	Event.AnomalyCode = TEXT("Code:002");
	Event.Location = GetActorLocation();
	Event.TargetLocation = DetectedAgent->GetActorLocation();
	Event.NearestObstacleDistance = Distance;
	Event.bSafetyZoneStatus = true;

	switch (DetectedAgent->AgentType)
	{
	case EActorType::AtlasRobot:
		Event.InterrupterType = EInterrupterType::AtlasRobot;
		break;
	case EActorType::TransportRobot:
		Event.InterrupterType = EInterrupterType::TransportRobot;
		break;
	case EActorType::NPCHuman:
		Event.InterrupterType = EInterrupterType::NPC;
		break;
	default:
		break;
	}

	EventBus->PublishAnomaly(Event);
}
