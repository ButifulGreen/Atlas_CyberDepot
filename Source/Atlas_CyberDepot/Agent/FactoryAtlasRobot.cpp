// Copyright Epic Games, Inc. All Rights Reserved.

#include "Agent/FactoryAtlasRobot.h"
#include "Atlas_CyberDepot.h"
#include "Agent/FactoryTransportRobot.h"
#include "Agent/FactoryAIController.h"
#include "Infrastructure/LogisticsItem.h"
#include "Infrastructure/StorageShelf.h"
#include "Infrastructure/HorizontalTray.h"
#include "Infrastructure/IdleWaitingZone.h"
#include "Assignment/OutboundDispatchSubsystem.h"
#include "Assignment/InventoryOrderSubsystem.h"
#include "Assignment/SmartFactoryManager.h"
#include "Repair/RepairProgressComponent.h"
#include "EventBus/FactoryEventBusSubsystem.h"
#include "Kismet/GameplayStatics.h"
#include "Net/UnrealNetwork.h"
#include "Animation/AnimInstance.h"
#include "Animation/AnimMontage.h"
#include "Navigation/PathFollowingComponent.h"

AFactoryAtlasRobot::AFactoryAtlasRobot()
{
	AgentType = EActorType::AtlasRobot;
	RepairComponent = CreateDefaultSubobject<URepairProgressComponent>(TEXT("RepairComponent"));
}

void AFactoryAtlasRobot::BeginPlay()
{
	Super::BeginPlay();

	// 버그 수정(사용자 리포트, 2026-07-26) — BeginPlay 시점의 즉시 바인딩 시도는 AnimInstance가 아직
	// 없으면 조용히 스킵됐다(아래 참고). OnAnimInitialized에 걸어 AnimInstance가 실제로 만들어질 때마다
	// (지금 이미 있으면 즉시, 나중에 (재)생성되면 그때) 항상 바인딩되도록 한다.
	if (USkeletalMeshComponent* MeshComp = GetMesh())
	{
		MeshComp->OnAnimInitialized.AddDynamic(this, &AFactoryAtlasRobot::BindMontageNotifyDelegate);
	}
	BindMontageNotifyDelegate();
}

void AFactoryAtlasRobot::BindMontageNotifyDelegate()
{
	// 버그 수정(사용자 리포트, 2026-07-26) — 그랩 몽타주의 Notify를 받아 배송로봇 핸드오프 완료 신호로
	// 잇기 위한 바인딩. 예전엔 BeginPlay에서 한 번만 시도해서, GetAnimInstance()가 그 시점에 아직
	// nullptr이면(스켈레탈 메시 컴포넌트 초기화가 액터 BeginPlay보다 늦게 끝나는 경우 실기 확인됨)
	// 바인딩 자체가 영원히 안 걸려 GrabContact Notify가 몽타주 어디에 있든 C++까지 절대 안 닿았다
	// (몽타주는 정상 재생되는데 부착/해제만 전혀 안 일어나는 증상으로 재현). OnAnimInitialized가 여러 번
	// 발동해도 같은 델리게이트를 중복 등록하지 않도록 먼저 제거 후 다시 건다.
	UAnimInstance* AnimInstance = GetMesh() ? GetMesh()->GetAnimInstance() : nullptr;
	// 디버그 편의(사용자 리포트, 2026-07-26) — 바인딩 시도 자체가 유효한 AnimInstance로 실제 이뤄졌는지
	// 확인용. 이 로그가 "Invalid"로만 계속 찍히면 바인딩 타이밍이 여전히 원인, "Valid"인데도 Notify가
	// 안 뜨면 다른 원인(이름 불일치 등)으로 좁혀진다.
	UE_LOG(LogFactoryDispatch, Log, TEXT("[%s] BindMontageNotifyDelegate 시도 — AnimInstance=%s"),
		*DisplayName, AnimInstance ? TEXT("Valid") : TEXT("Invalid"));
	if (AnimInstance)
	{
		AnimInstance->OnPlayMontageNotifyBegin.RemoveDynamic(this, &AFactoryAtlasRobot::OnMontageNotifyBegin);
		AnimInstance->OnPlayMontageNotifyBegin.AddDynamic(this, &AFactoryAtlasRobot::OnMontageNotifyBegin);
	}
}

bool AFactoryAtlasRobot::IsMaintenanceDue() const
{
	return OperationCount >= MaintenanceThreshold;
}

float AFactoryAtlasRobot::GetOperationRatio() const
{
	return MaintenanceThreshold > 0 ? static_cast<float>(OperationCount) / MaintenanceThreshold : 0.f;
}

void AFactoryAtlasRobot::ApplyRestDecay(int32 Amount)
{
	OperationCount = FMath::Max(0, OperationCount - Amount);
}

bool AFactoryAtlasRobot::TryGetCarriedItemType(EItemType& OutItemType) const
{
	if (!HeldItem)
	{
		return false;
	}

	OutItemType = HeldItem->ItemType;
	return true;
}

void AFactoryAtlasRobot::ResumeAfterRepair()
{
	// 버그 수정 — 고장 직전 진행 중이던 배정이 남아있으면(자연 발생 고장은 항상 Working 도중 롤링되므로
	// CurrentAssignment가 유효하다) Idle로 내리지 않고 Working으로 복귀시킨다. OnWorkingTick의
	// ZoneRetryIntervalSeconds 재시도 루프가 ContinueShelfAssignment/ContinueTrayAssignment를 다시
	// 호출해주는데, 이 함수들은 PendingSlotReservation/HeldItem을 보고 재진입 안전하게 이어서 처리하도록
	// 이미 설계돼 있다(원래는 Idle로 빠져 OnWorkingTick 자체가 다시 호출되지 않아 영영 멈춰있었다).
	// 전제(2026-08-06) — 이 함수는 URepairProgressComponent::OnRepairCompleted가 "대상이 Broken이었을
	// 때만" 호출한다. 그 가드를 없애면 QuickCheck(멈추지 않는 정비) 완료 시 이동 중인 로봇까지 Working으로
	// 덮어써 그래프 이동 도중 작업이 시작된다 — 그쪽 주석 참고.
	if (CurrentAssignment.IsValid())
	{
		SetState(EAgentState::Working);
		return;
	}

	Super::ResumeAfterRepair();

	if (UWorld* World = GetWorld())
	{
		if (UOutboundDispatchSubsystem* Dispatch = World->GetSubsystem<UOutboundDispatchSubsystem>())
		{
			Dispatch->TryDispatchIdleAgents();
		}
	}
}

float AFactoryAtlasRobot::ComputeCurrentBreakdownChance() const
{
	if (OperationCount < MaintenanceThreshold)
	{
		return 0.f;
	}

	const int32 OverageUnits = (OperationCount - MaintenanceThreshold) / OverageOperationsPerStep;
	const float Chance = BreakdownChanceBase + static_cast<float>(OverageUnits) * BreakdownChanceOverageMultiplier;
	return FMath::Min(Chance, MaxBreakdownChanceCap);
}

void AFactoryAtlasRobot::AcceptStationAssignment(const FStationAssignment& Assignment, const FPendingSlotReservation* InheritedSlot)
{
	LeaveIdleZoneIfParked();
	// 버그 수정 — 웨이포인트 그래프로 이동하던 도중(대기실行 등) 새 배정이 끼어들면, 그때 쥐고 있던 노드
	// 예약을 반납할 기회 없이 CurrentAssignment/StartCurrentAssignment로 바로 넘어가 그 노드가 영구
	// 점유 상태로 남았다(FactoryAgentBase::AbandonAnyActiveWaypointRoute 주석 참고).
	AbandonAnyActiveWaypointRoute();

	// 버그 수정(사용자 리포트, 2026-08-04) — 새 배정은 항상 "아직 아무것도 집지 않은" 상태에서 시작해야
	// 한다(ResetCurrentLegProgress 주석 참고).
	ResetCurrentLegProgress();

	CurrentAssignment = Assignment;

	if (InheritedSlot)
	{
		// 버그 수정(사용자 지시, 소프트 핸드오프 폐기) — 예전엔 여기서 그냥 return해 핸드오프 인수가 실제로는
		// 동작하지 않았다(대체 아틀라스가 스테이징 지점에 도착해도 도착 신호가 채워지지 않아 아무 일도
		// 안 일어남). 이제 From이 멈춘 바로 그 슬롯/트립(InheritedSlot)을 그대로 물려받아 존 재예약·새 슬롯
		// 팝 없이 곧장 실제 작업 위치로 이동한다.
		PendingSlotReservation = *InheritedSlot;

		AFactoryAIController* AIController = Cast<AFactoryAIController>(GetController());
		if (!AIController)
		{
			UE_LOG(LogFactoryDispatch, Warning, TEXT("[%s] AcceptStationAssignment(핸드오프) 실패 — AFactoryAIController가 없음"), *DisplayName);
			return;
		}

		SetState(EAgentState::Moving);
		IgnoreTransportRobotForCurrentTrip(AIController);

		FVector Destination;
		if (AHorizontalTray* Tray = Cast<AHorizontalTray>(CurrentAssignment.TargetZoneOwner.Get()))
		{
			Destination = Tray->GetAtlasWorkLocation();
		}
		else if (AStorageShelf* Shelf = Cast<AStorageShelf>(CurrentAssignment.TargetZoneOwner.Get()))
		{
			Destination = Shelf->GetAtlasWorkLocation(PendingSlotReservation.FloorIndex, PendingSlotReservation.SlotIndex, CurrentAssignment.ZoneType);
		}
		else
		{
			UE_LOG(LogFactoryDispatch, Warning, TEXT("[%s] AcceptStationAssignment(핸드오프) 실패 — TargetZoneOwner가 Tray도 Shelf도 아님"), *DisplayName);
			return;
		}

		TryRequestWaypointRoute(nullptr, Destination);
	}
	else
	{
		StartCurrentAssignment();
	}

	if (UGameInstance* GI = GetGameInstance())
	{
		if (UFactoryEventBusSubsystem* EventBus = GI->GetSubsystem<UFactoryEventBusSubsystem>())
		{
			FTaskLifecycleEvent Event;
			Event.Timestamp = FDateTime::UtcNow();
			Event.EventID = FGuid::NewGuid();
			Event.TaskOrAssignmentID = Assignment.AssignmentID;
			Event.EventType = ETaskLifecycleEventType::Assigned;
			Event.ActorID = AgentID;
			Event.ActorType = AgentType;
			EventBus->PublishTaskLifecycle(Event);
		}
	}
}

void AFactoryAtlasRobot::TriggerBreakdown()
{
	SetState(EAgentState::Broken);
	UE_LOG(LogFactoryDispatch, Log, TEXT("[Repair] %s 고장 발생(Broken) — FullRepair 정비 요청"), *DisplayName);

	if (UGameInstance* GI = GetGameInstance())
	{
		if (UFactoryEventBusSubsystem* EventBus = GI->GetSubsystem<UFactoryEventBusSubsystem>())
		{
			FAnomalyEvent Event;
			Event.Timestamp = FDateTime::UtcNow();
			Event.LogID = FGuid::NewGuid();
			Event.Severity = EEventSeverity::Critical;
			Event.ActorID = AgentID;
			Event.ActorType = AgentType;
			Event.AnomalyCode = TEXT("Code:005");
			Event.Location = GetActorLocation();
			Event.RiskValue = ComputeCurrentBreakdownChance();
			EventBus->PublishAnomaly(Event);
		}
	}

	if (UWorld* World = GetWorld())
	{
		if (AMSmartFactoryManager* Manager = World->GetGameState<AMSmartFactoryManager>())
		{
			Manager->RequestMaintenance(this, ERepairType::FullRepair);
		}
	}
}

void AFactoryAtlasRobot::EvaluateRotationOrContinue()
{
	if (FMath::FRand() < ComputeCurrentBreakdownChance())
	{
		TriggerBreakdown();
		return;
	}

	if (!IsMaintenanceDue())
	{
		return;
	}

	TArray<AActor*> FoundZones;
	UGameplayStatics::GetAllActorsOfClass(GetWorld(), AIdleWaitingZone::StaticClass(), FoundZones);

	for (AActor* ZoneActor : FoundZones)
	{
		AIdleWaitingZone* Zone = Cast<AIdleWaitingZone>(ZoneActor);
		if (!Zone || !Zone->IsUsableBy(EActorType::AtlasRobot))
		{
			continue;
		}

		AFactoryAtlasRobot* RestedAtlas = Cast<AFactoryAtlasRobot>(Zone->FindRestedOccupant());
		if (!RestedAtlas)
		{
			continue;
		}

		if (UOutboundDispatchSubsystem* Dispatch = GetWorld()->GetSubsystem<UOutboundDispatchSubsystem>())
		{
			Dispatch->HandoffStationAssignment(CurrentAssignment.AssignmentID, this, RestedAtlas);
		}
		return;
	}

	// 교대 가능한 로봇을 못 찾으면 기존 배정을 유지한 채 계속 진행한다.
}

void AFactoryAtlasRobot::HandOffCurrentAssignmentAndRest()
{
	// 버그 수정(사용자 지시, 소프트 핸드오프 폐기) — 대체 아틀라스가 도착할 때까지 기다리지 않고, 핸드오프가
	// 결정된 바로 그 순간 자리를 비운다. Dispatch->TryDispatchIdleAgents() 같은 재배정 스윕을 거치면 다른
	// 대기 작업을 집어 계속 일할 수 있어(정비가 필요해서 교대한 취지가 무색해짐) 곧장 대기실로만 보낸다.
	AbandonAnyActiveWaypointRoute();

	CurrentAssignment = FStationAssignment();
	PendingSlotReservation = FPendingSlotReservation();
	ResetCurrentLegProgress();

	SetState(EAgentState::Idle);
	TryHeadToIdleZone();
}

void AFactoryAtlasRobot::ResetCurrentLegProgress()
{
	bHasGrabbedForCurrentLeg = false;
	bHasDeliveredForCurrentLeg = false;

	// 사용자 지시(2026-08-05) — 대상 정렬 회전 도중에 leg가 중단되면(재배정/고장/이동 실패) 보류된
	// 그랩을 폐기한다. 안 그러면 회전만 뒤늦게 끝나며 이미 무효해진 대상으로 몽타주가 재생된다.
	if (bHasPendingGrabMontage)
	{
		UE_LOG(LogFactoryDispatch, Log, TEXT("[%s] leg 중단 — 정렬 대기 중이던 그랩을 폐기"), *DisplayName);
		PendingGrabMontage = nullptr;
		bHasPendingGrabMontage = false;
	}
}

bool AFactoryAtlasRobot::PopNextReservedSlot()
{
	if (CurrentAssignment.ReservedSlots.Num() == 0)
	{
		return false;
	}

	const FReservedSlotEntry Entry = CurrentAssignment.ReservedSlots[0];
	CurrentAssignment.ReservedSlots.RemoveAt(0);

	PendingSlotReservation.bIsValid = true;
	PendingSlotReservation.FloorIndex = Entry.SlotCoord.X;
	PendingSlotReservation.SlotIndex = Entry.SlotCoord.Y;
	PendingSlotReservation.TripTaskID = Entry.TripTaskID;
	return true;
}

bool AFactoryAtlasRobot::TransferItem(AActor* Source, AActor* Destination)
{
	// 버그 수정(사용자 리포트, 2026-07-26) — ContinueShelfAssignment/ContinueTrayAssignment의
	// "if (!HeldItem) { TransferItem(...); }" 재시도 가드는 예전엔 TransferItem 안에서 HeldItem이
	// 그 자리에서 즉시 채워지는 것을 전제로 했다. 부착이 GrabContact 시점까지 미뤄지면서(위 시각 요소
	// 지연 참고), 그 사이 ZoneRetryIntervalSeconds마다 도는 재시도 틱이 HeldItem이 여전히 비어있는 걸
	// 보고 같은 leg를 매번 다시 호출해, 몽타주가 GrabContact에 도달하기도 전에 계속 재시작되는 회귀가
	// 실기에서 재현됐다("움찔거리다 이상한 포즈로 굳는" 증상). 이미 보류된 액션이 있으면(아직 GrabContact
	// 전) 새 시도를 조용하지 않게(로그만 Log 레벨로 낮춰) 거부 — 정상적인 대기 상황이라 Warning은 과함.
	if (PendingGrabContactAction)
	{
		UE_LOG(LogFactoryDispatch, Log, TEXT("[%s] TransferItem 재진입 거부 — 이전 그랩/배치가 아직 GrabContact 대기 중"), *DisplayName);
		return false;
	}

	// (2026-08-06) 한때 여기에 "이동 중 거부"와 "작업 지점 이탈 거부" 두 가드가 있었다. TransferItem은
	// 장부를 옮기는 함수라 false를 돌려주는 것 말고 흐름을 되돌릴 수단이 없어, 이탈이 확인돼도 재접근을
	// 걸지 못하고 같은 거부만 무한 반복했다(영구 정지). 두 판정은 "지금 작업을 시작해도 되는가"라는
	// 흐름 조건이므로 호출부의 EnsureAtWorkLocationOrReapproach()로 옮겼다.

	// 버그 수정 — RemainingCount 감소는 "이 유닛이 이 아틀라스의 책임을 떠나는" 순간(Destination 분기의
	// 성공 시점)에만 여기서 직접 처리한다. 호출부가 결과를 확인 안 하고 별도로 감소시키던 방식은
	// 실패해도 카운트가 줄어 물건이 손에 남은 채 배정이 거짓으로 완료 처리되는 문제가 있었다.

	// 버그 수정(사용자 지시) — 이번 호출이 배송로봇 핸드오프가 아니면(선반/트레이) 이전 호출에서 남은
	// 값이 새지 않도록 매번 초기화. 배송로봇 분기에서만 아래에서 다시 세팅한다.
	PendingHandoffNotifyRobot = nullptr;
	PendingGrabContactAction = nullptr;

	if (AStorageShelf* SourceShelf = Cast<AStorageShelf>(Source))
	{
		if (!PendingSlotReservation.bIsValid)
		{
			UE_LOG(LogFactoryDispatch, Warning, TEXT("[%s] TransferItem(Shelf->) 실패 — PendingSlotReservation이 유효하지 않음"), *DisplayName);
			return false;
		}

		const int32 FloorIndex = PendingSlotReservation.FloorIndex;
		const int32 SlotIndex = PendingSlotReservation.SlotIndex;

		// 방어 코드 — 예약(ReserveNextSlot) 시점과 실제 인출 시점 사이에 아이템이 무효화됐다면
		// 슬롯만 정리하고 실패 처리한다(현재 코드베이스에선 도달 경로가 없지만, 향후 아이템 파괴/despawn
		// 기능이 생기면 실제로 일어날 수 있어 미리 막아둔다).
		ALogisticsItem* Item = SourceShelf->GetItemAt(FloorIndex, SlotIndex);
		if (!Item)
		{
			UE_LOG(LogFactoryDispatch, Warning, TEXT("[%s] TransferItem(Shelf->) 실패 — %s의 (Floor=%d, Slot=%d)에 아이템이 없음"),
				*DisplayName, *SourceShelf->GetName(), FloorIndex, SlotIndex);
			SourceShelf->ConfirmOutboundRemoved(FloorIndex, SlotIndex);
			PendingSlotReservation = FPendingSlotReservation();
			return false;
		}

		// 사용자 지시(2026-07-26) — 시각적 부착은 GrabContact 시점으로 미룬다(PlayGrabMontage보다 먼저
		// 세팅해야 몽타주 미배정 폴백이 즉시 소비할 수 있음). 장부 처리(ConfirmOutboundRemoved/인벤토리)는
		// 그대로 즉시 처리.
		TWeakObjectPtr<ALogisticsItem> WeakItem = Item;
		PendingGrabContactAction = [this, WeakItem]()
		{
			if (ALogisticsItem* ResolvedItem = WeakItem.Get())
			{
				AttachHeldItem(ResolvedItem);
			}
		};
		PlayGrabMontage(GetShelfGrabMontage(FloorIndex), SourceShelf->GetSlotMarkerTransform(FloorIndex, SlotIndex).GetLocation());

		SourceShelf->ConfirmOutboundRemoved(FloorIndex, SlotIndex);
		if (UWorld* World = GetWorld())
		{
			if (UInventoryOrderSubsystem* Inventory = World->GetSubsystem<UInventoryOrderSubsystem>())
			{
				Inventory->OnOutboundRemoved(Item->ItemType, 1);
			}
		}

		// 버그 수정 — PendingSlotReservation을 여기서 즉시 비우지 않는다. 배송로봇에게 건네줄 때까지
		// 같은 슬롯 좌표가 필요한데(ContinueShelfAssignment의 RobotRendezvous 계산), 한 다리(leg)가
		// 완전히 끝날 때까지는 살려두고 ContinueShelfAssignment가 PopNextReservedSlot으로 갱신한다.
		return true;
	}

	if (AStorageShelf* DestShelf = Cast<AStorageShelf>(Destination))
	{
		if (!HeldItem || !PendingSlotReservation.bIsValid)
		{
			UE_LOG(LogFactoryDispatch, Warning, TEXT("[%s] TransferItem(->Shelf) 실패 — HeldItem=%s, PendingSlotReservation.bIsValid=%s"),
				*DisplayName, HeldItem ? TEXT("있음") : TEXT("없음"), PendingSlotReservation.bIsValid ? TEXT("true") : TEXT("false"));
			return false;
		}

		const int32 FloorIndex = PendingSlotReservation.FloorIndex;
		const int32 SlotIndex = PendingSlotReservation.SlotIndex;

		ALogisticsItem* Item = HeldItem;

		// 사용자 지시(2026-07-26) — 시각적 해제+최종 스냅 위치 지정은 GrabContact 시점으로 미룬다
		// (PlayGrabMontage보다 먼저 세팅). ConfirmInbound는 데이터 모델(Slots)만 갱신할 뿐 액터 위치는
		// 옮기지 않으므로 즉시 처리해도 무방 — 장부 처리는 그대로 즉시.
		const FVector SnapLocation = DestShelf->GetSlotMarkerTransform(FloorIndex, SlotIndex).GetLocation();
		TWeakObjectPtr<ALogisticsItem> WeakItem = Item;
		PendingGrabContactAction = [this, WeakItem, SnapLocation]()
		{
			DetachHeldItem();
			// 버그 수정 — DetachHeldItem(KeepWorldTransform)은 아틀라스 손 위치에 그대로 두기만 한다.
			// AHorizontalTray::OnItemPlacedByAtlas와 동일하게 실제 슬롯 마커 위치로 명시적으로 스냅해야
			// 물품이 선반에 놓인다.
			if (ALogisticsItem* ResolvedItem = WeakItem.Get())
			{
				ResolvedItem->SetActorLocation(SnapLocation);
			}
		};
		PlayGrabMontage(GetShelfGrabMontage(FloorIndex), SnapLocation);

		DestShelf->ConfirmInbound(FloorIndex, SlotIndex, Item);
		if (UWorld* World = GetWorld())
		{
			if (UInventoryOrderSubsystem* Inventory = World->GetSubsystem<UInventoryOrderSubsystem>())
			{
				Inventory->OnInboundArrived(Item->ItemType, 1);
			}
		}

		// 버그 수정(사용자 리포트, 2026-08-04) — 예전엔 여기서 PendingSlotReservation을 즉시 비웠다("이
		// 호출은 항상 leg의 마지막 단계라 안전하다"는 전제). 그런데 부착/해제가 GrabContact로 지연되면서
		// leg 완료 판정도 다음 틱으로 밀렸고, 그 다음 틱의 ContinueShelfAssignment가 맨 위
		// `!PendingSlotReservation.bIsValid` 가드에 걸려 return해버려 OnAssignmentExhausted에 영원히
		// 도달하지 못했다(모든 아틀라스가 적재 후 Working 상태로 굳는 증상 — 실기 확인). 예약은 leg가
		// 완전히 끝날 때까지 유지하고, PopNextReservedSlot(다음 슬롯으로 덮어쓰기) 또는
		// OnAssignmentExhausted(초기화)가 정리한다 — Source 분기(선반에서 꺼내기)와 동일한 수명 규칙.
		--CurrentAssignment.RemainingCount;
		return true;
	}

	if (AHorizontalTray* SourceTray = Cast<AHorizontalTray>(Source))
	{
		if (ALogisticsItem* Item = SourceTray->CurrentItem.Get())
		{
			// 사용자 지시(2026-07-26) — 시각적 부착은 GrabContact 시점으로 미룬다. OnItemCleared는
			// 데이터 모델(CurrentItem)만 갱신하므로 즉시 처리해도 무방.
			TWeakObjectPtr<ALogisticsItem> WeakItem = Item;
			PendingGrabContactAction = [this, WeakItem]()
			{
				if (ALogisticsItem* ResolvedItem = WeakItem.Get())
				{
					AttachHeldItem(ResolvedItem);
				}
			};
			PlayGrabMontage(GrabMontage_Tray, SourceTray->ItemEndMarker ? SourceTray->ItemEndMarker->GetComponentLocation() : SourceTray->GetActorLocation());

			SourceTray->OnItemCleared();

			// 버그 수정(대기열 신설) — Quantity>1 입고 주문의 나머지가 대기열에 있으면, 입고 트레이가
			// 빈 직후(=지금) 바로 이어서 흘려보낸다.
			if (SourceTray->Direction == ETrayDirection::Inbound)
			{
				if (UInventoryOrderSubsystem* InventoryOrders = GetWorld()->GetSubsystem<UInventoryOrderSubsystem>())
				{
					UE_LOG(LogFactoryDispatch, Log, TEXT("[%s] Inbound 트레이(%s) 비움 — %s 대기열 확인 트리거"),
						*DisplayName, *SourceTray->GetName(), *UEnum::GetValueAsString(SourceTray->BoundItemType));
					InventoryOrders->OnInboundTrayCleared(SourceTray->BoundItemType);
				}
				else
				{
					UE_LOG(LogFactoryDispatch, Warning, TEXT("[%s] Inbound 트레이(%s) 비움 — UInventoryOrderSubsystem을 못 찾아 대기열 확인 스킵"),
						*DisplayName, *SourceTray->GetName());
				}
			}

			return true;
		}
		UE_LOG(LogFactoryDispatch, Warning, TEXT("[%s] TransferItem(Tray->) 실패 — %s에 CurrentItem이 없음"), *DisplayName, *SourceTray->GetName());
		return false;
	}

	if (AHorizontalTray* DestTray = Cast<AHorizontalTray>(Destination))
	{
		if (!HeldItem)
		{
			UE_LOG(LogFactoryDispatch, Warning, TEXT("[%s] TransferItem(->Tray) 실패 — HeldItem이 없음"), *DisplayName);
			return false;
		}

		ALogisticsItem* Item = HeldItem;

		// 사용자 지시(2026-07-26) — 시각적 해제+트레이 종점 스냅(OnItemPlacedByAtlas)을 GrabContact
		// 시점으로 미룬다. RemainingCount 감소는 그대로 즉시.
		TWeakObjectPtr<ALogisticsItem> WeakItem = Item;
		TWeakObjectPtr<AHorizontalTray> WeakDestTray = DestTray;
		PendingGrabContactAction = [this, WeakItem, WeakDestTray]()
		{
			DetachHeldItem();
			if (ALogisticsItem* ResolvedItem = WeakItem.Get())
			{
				if (AHorizontalTray* ResolvedTray = WeakDestTray.Get())
				{
					ResolvedTray->OnItemPlacedByAtlas(ResolvedItem);
				}
			}
		};
		PlayGrabMontage(GrabMontage_Tray, DestTray->ItemEndMarker ? DestTray->ItemEndMarker->GetComponentLocation() : DestTray->GetActorLocation());

		--CurrentAssignment.RemainingCount;
		return true;
	}

	if (AFactoryTransportRobot* SourceRobot = Cast<AFactoryTransportRobot>(Source))
	{
		if (ALogisticsItem* Item = SourceRobot->PayloadItem)
		{
			PendingHandoffNotifyRobot = SourceRobot;

			// 사용자 지시(2026-07-26) — 아틀라스 손 부착 + 로봇 페이로드 소켓 해제를 GrabContact
			// 시점에 같이 실행해, 핸드오프 양쪽이 같은 순간에 아이템이 옮겨가 보이게 한다.
			TWeakObjectPtr<ALogisticsItem> WeakItem = Item;
			TWeakObjectPtr<AFactoryTransportRobot> WeakRobot = SourceRobot;
			// 버그 수정(사용자 리포트, 2026-08-06) — 순서가 반대였다. 아틀라스 손에 부착한 직후
			// DetachPayloadVisualOnly()가 같은 아이템에 DetachFromActor를 걸어 방금 만든 부착을 그대로
			// 풀어버렸다(그 함수는 "내 소켓에서 뗀다"가 아니라 무조건 부모에서 뗀다). 결과적으로 물품은
			// 핸드오프 지점 월드 좌표에 그대로 멈춰 아틀라스를 따라가지 않다가, 다음 GrabContact의
			// SetActorLocation(선반칸/트레이 스냅)에서 순간이동하는 것처럼 보였다.
			// 로봇 소켓에서 먼저 뗀 다음 아틀라스 손에 붙인다(반대 방향 핸드오프와 동일한 순서).
			PendingGrabContactAction = [this, WeakItem, WeakRobot]()
			{
				if (AFactoryTransportRobot* ResolvedRobot = WeakRobot.Get())
				{
					ResolvedRobot->DetachPayloadVisualOnly();
				}
				if (ALogisticsItem* ResolvedItem = WeakItem.Get())
				{
					AttachHeldItem(ResolvedItem);
				}
			};
			PlayGrabMontage(GrabMontage_TransportRobot, SourceRobot->GetItemSocketWorldLocation());

			SourceRobot->OnItemCollectedByAtlas();
			return true;
		}
		UE_LOG(LogFactoryDispatch, Warning, TEXT("[%s] TransferItem(Robot->) 실패 — %s의 PayloadItem이 없음"), *DisplayName, *SourceRobot->DisplayName);
		return false;
	}

	if (AFactoryTransportRobot* DestRobot = Cast<AFactoryTransportRobot>(Destination))
	{
		if (!HeldItem)
		{
			UE_LOG(LogFactoryDispatch, Warning, TEXT("[%s] TransferItem(->Robot) 실패 — HeldItem이 없음"), *DisplayName);
			return false;
		}

		PendingHandoffNotifyRobot = DestRobot;

		// 사용자 지시(2026-07-26) — 아틀라스 손 해제 + 로봇 페이로드 소켓 부착을 GrabContact 시점에
		// 같이 실행해, 핸드오프 양쪽이 같은 순간에 아이템이 옮겨가 보이게 한다.
		ALogisticsItem* Item = HeldItem;
		TWeakObjectPtr<ALogisticsItem> WeakItem = Item;
		TWeakObjectPtr<AFactoryTransportRobot> WeakRobot = DestRobot;
		PendingGrabContactAction = [this, WeakItem, WeakRobot]()
		{
			DetachHeldItem();
			if (AFactoryTransportRobot* ResolvedRobot = WeakRobot.Get())
			{
				ResolvedRobot->AttachPayloadVisualOnly(WeakItem.Get());
			}
		};
		PlayGrabMontage(GrabMontage_TransportRobot, DestRobot->GetItemSocketWorldLocation());

		DestRobot->OnItemGivenByAtlas();
		--CurrentAssignment.RemainingCount;
		return true;
	}

	UE_LOG(LogFactoryDispatch, Warning, TEXT("[%s] TransferItem 실패 — Source/Destination이 어떤 타입과도 매치되지 않음"), *DisplayName);
	return false;
}

void AFactoryAtlasRobot::OnArrivedAtDestination()
{
	if (TryHandleWaypointRouteArrival())
	{
		return;
	}

	if (TryHandleIdleZoneArrival())
	{
		return;
	}

	if (!CurrentAssignment.TargetZoneOwner.IsValid())
	{
		return;
	}

	SetState(EAgentState::Working);

	EvaluateRotationOrContinue();
	if (CurrentState == EAgentState::Broken)
	{
		return;
	}

	// 사용자 지시(2026-08-05) — 작업 지점에 도착하면 작업 마커를 바라본다. 그랩 몽타주가 정면 기준으로
	// 제작돼 있어, 몸이 마커를 향하지 않으면 팔이 엉뚱한 방향으로 뻗는 것처럼 보인다.
	FVector WorkMarkerLocation;
	if (TryGetWorkMarkerLocation(WorkMarkerLocation))
	{
		BeginTurnInPlaceToFaceRotation(ComputeYawToFaceLocation(WorkMarkerLocation));
	}

	if (Cast<AHorizontalTray>(CurrentAssignment.TargetZoneOwner.Get()))
	{
		ContinueTrayAssignment();
	}
	else if (Cast<AStorageShelf>(CurrentAssignment.TargetZoneOwner.Get()))
	{
		ContinueShelfAssignment();
	}
}

void AFactoryAtlasRobot::OnMoveFailedPermanently()
{
	Super::OnMoveFailedPermanently();

	if (!CurrentAssignment.TargetZoneOwner.IsValid())
	{
		// 대기실 이동 등 CurrentAssignment와 무관한 이동 실패 — 정리할 존/배정이 없다.
		SetState(EAgentState::Idle);
		return;
	}

	// 버그 수정 — 목적지가 근본적으로 도달 불가능하면(레벨 지오메트리 등) 로봇이 CurrentAssignment를
	// 영원히 붙든 채 Moving에 멈춰 함대에서 영구 이탈했다. 존을 반납하고 Idle로 복귀시켜 최소한 이 로봇
	// 자체는 다른 작업을 계속 받게 한다. 실패한 배정 자체는 자동 재큐잉하지 않는다 — 같은 지점이 원인이면
	// 다음 로봇도 똑같이 실패해 함대 전체가 연쇄적으로 멈출 수 있다. 대신 로그로 레벨 점검이 필요함을 알린다.
	// 버그 수정(사용자 지시) — 자동 재큐잉은 없다고 위에 적어놨었지만, 회피가 막히는 지점에서 배정이
	// 조용히 죽어 사이클 전체가 멈추는 빈도가 테스트를 막을 정도로 잦아 재큐잉을 추가한다. 근본 원인
	// (정지 에이전트+선반 사이 회피 국소최소)은 별도로 다룬다 — 같은 지점이 계속 막히면 다음 아틀라스도
	// 반복 실패할 수 있다는 트레이드오프는 감수.
	UE_LOG(LogFactoryDispatch, Error, TEXT("[%s] 목적지 도달 불가로 배정(%s, 대상=%s)을 포기 — 레벨 NavMesh/지오메트리 또는 혼잡 점검 필요. 재큐잉함"),
		*DisplayName, *CurrentAssignment.AssignmentID.ToString(),
		CurrentAssignment.TargetZoneOwner.IsValid() ? *CurrentAssignment.TargetZoneOwner->GetName() : TEXT("Invalid"));

	if (AStorageShelf* Shelf = Cast<AStorageShelf>(CurrentAssignment.TargetZoneOwner.Get()))
	{
		if (CurrentAssignment.ZoneType == EWorkZoneType::ShelfInboundZone)
		{
			Shelf->ReleaseInboundZone(this);
		}
		else if (CurrentAssignment.ZoneType == EWorkZoneType::ShelfOutboundZone)
		{
			Shelf->ReleaseOutboundZone(this);
		}
	}
	else if (AHorizontalTray* Tray = Cast<AHorizontalTray>(CurrentAssignment.TargetZoneOwner.Get()))
	{
		Tray->ReleaseWorkZone();
	}

	UOutboundDispatchSubsystem* Dispatch = GetWorld() ? GetWorld()->GetSubsystem<UOutboundDispatchSubsystem>() : nullptr;
	if (Dispatch)
	{
		// ActiveStationAssignments에 남아있는 원본 항목을 제거(AssignedAtlas가 이 로봇을 가리킨 채
		// 방치되면 영원히 아무도 못 건드리는 유령 배정이 된다).
		Dispatch->OnStationAssignmentCompleted(CurrentAssignment.AssignmentID);

		// PendingSlotReservation은 PopNextReservedSlot이 ReservedSlots에서 이미 꺼내온 "진행 중이던"
		// 슬롯이라 CurrentAssignment.ReservedSlots엔 더 이상 없다 — 재큐잉 전에 앞쪽에 되돌려 놔야
		// 이 슬롯(이미 물리적으로 예약된 재고 슬롯)이 유실되지 않는다.
		FStationAssignment RequeueTarget = CurrentAssignment;
		if (PendingSlotReservation.bIsValid)
		{
			FReservedSlotEntry RestoredEntry;
			RestoredEntry.SlotCoord = FIntPoint(PendingSlotReservation.FloorIndex, PendingSlotReservation.SlotIndex);
			RestoredEntry.TripTaskID = PendingSlotReservation.TripTaskID;
			RequeueTarget.ReservedSlots.Insert(RestoredEntry, 0);
		}
		Dispatch->RequeueStationAssignment(RequeueTarget);
	}

	CurrentAssignment = FStationAssignment();
	PendingSlotReservation = FPendingSlotReservation();
	ResetCurrentLegProgress();
	SetState(EAgentState::Idle);

	// 버그 수정 — 방금 재큐잉한 배정을 이 스윕이 같은(방금 실패한) 아틀라스에게 그 자리에서 다시 쥐어줄
	// 수 있다. 동기 호출 그대로 두면 StartCurrentAssignment→이동 실패가 같은 콜스택 안에서 곧장
	// OnMoveFailedPermanently를 다시 불러 재귀로 이어질 위험이 있다(재현된 스택 오버플로우의 직접 원인 —
	// MoveFailureRetryCount 리셋 누락과 결합해 실제로 터짐). EnqueueInboundWork와 동일하게 다음 틱으로 미룬다.
	if (Dispatch)
	{
		if (UWorld* World = GetWorld())
		{
			World->GetTimerManager().SetTimerForNextTick(FTimerDelegate::CreateUObject(Dispatch, &UOutboundDispatchSubsystem::TryDispatchIdleAgents));
		}
	}
}

void AFactoryAtlasRobot::OnWorkingTick(float DeltaTime)
{
	Super::OnWorkingTick(DeltaTime);

	if (!CurrentAssignment.TargetZoneOwner.IsValid())
	{
		return;
	}

	ZoneRetryTimer += DeltaTime;
	if (ZoneRetryTimer < ZoneRetryIntervalSeconds)
	{
		return;
	}
	ZoneRetryTimer = 0.f;

	if (Cast<AHorizontalTray>(CurrentAssignment.TargetZoneOwner.Get()))
	{
		ContinueTrayAssignment();
	}
	else if (Cast<AStorageShelf>(CurrentAssignment.TargetZoneOwner.Get()))
	{
		ContinueShelfAssignment();
	}
}

void AFactoryAtlasRobot::StartCurrentAssignment()
{
	// 새로 시작하는 시도이므로, 이전에 걸려있던 재시도 타이머(경합 대기)가 있으면 대체한다.
	GetWorldTimerManager().ClearTimer(StartAssignmentRetryTimerHandle);

	AFactoryAIController* AIController = Cast<AFactoryAIController>(GetController());
	if (!AIController)
	{
		UE_LOG(LogFactoryDispatch, Warning, TEXT("[%s] StartCurrentAssignment 실패 — AFactoryAIController가 없음. CurrentAssignment가 시작되지 못하고 방치됨"), *DisplayName);
		return;
	}

	// 버그 수정 — 아래 존 점유 재시도 분기들이 SetState(Moving)보다 먼저 return해서, 방금 배정받은
	// 아틀라스가 첫 시도에서 하필 존이 점유 중이면 CurrentAssignment는 이미 찼는데 CurrentState는
	// Idle에 그대로 머물렀다. 자체 재시도 타이머(StartAssignmentRetryTimerHandle)는 이 아틀라스 본인의
	// 재시도는 보장하지만, 그 사이 배차 스윕이 "아직 유휴"로 오판해 이 아틀라스에게 다른 배정을
	// 또 시도하는 것까지는 막지 못한다(TryAssignIdleAtlas의 이중배정 방어에 걸려 거부되긴 하지만, 배송
	// 로봇 쪽과 동일한 근본 원인). 배정 시작 시도 자체가 시작되는 즉시 Moving으로 반영해 이 틈을 없앤다.
	SetState(EAgentState::Moving);

	if (AHorizontalTray* Tray = Cast<AHorizontalTray>(CurrentAssignment.TargetZoneOwner.Get()))
	{
		if (!Tray->TryReserveWorkZone(this))
		{
			// 버그 수정 — 예전엔 여기서 그냥 포기해 CurrentAssignment가 시작도 못 하고 영구 방치됐다
			// (CurrentState가 Idle에 머물러 배차 스윕에서도 이미 배정된 것으로 보여 재시도가 없었음).
			// 점유 중인 아틀라스가 끝날 때까지 같은 간격으로 재시도한다.
			UE_LOG(LogFactoryDispatch, Log, TEXT("[%s] StartCurrentAssignment 대기 — %s의 WorkZone이 다른 아틀라스 점유 중, %.1f초 후 재시도"),
				*DisplayName, *Tray->GetName(), ZoneRetryIntervalSeconds);
			GetWorldTimerManager().SetTimer(StartAssignmentRetryTimerHandle, this, &AFactoryAtlasRobot::StartCurrentAssignment, ZoneRetryIntervalSeconds, false);
			return;
		}

		// 버그 수정 — Tray도 Shelf와 동일하게 트립별 TripTaskID를 미리 꺼내둬야 FindWaitingTransportRobot이
		// 거리 대신 정확한 짝을 찾을 수 있다(Tray는 슬롯 개념이 없어 SlotCoord는 (-1,-1)로 무시됨).
		if (!PopNextReservedSlot())
		{
			UE_LOG(LogFactoryDispatch, Warning, TEXT("[%s] StartCurrentAssignment 실패 — %s에 ReservedSlots(TripTaskID)가 비어있음"), *DisplayName, *Tray->GetName());
			Tray->ReleaseWorkZone();
			return;
		}

		// 버그 수정(사용자 지시) — 여기가 예전부터 그래프를 아예 안 타는 순수 직행이었다(트레이는 마커까지
		// 거리가 짧다는 전제로 자유 이동만 써옴). 아틀라스가 Inbound/Outbound 웨이포인트를 쓸 수 있게 된
		// 이상 선반과 동일하게 그래프를 태워야 한다 — 안 그러면 정작 트래픽이 가장 몰리는 트레이 접근이
		// 이번 회피 재설계의 보호를 하나도 못 받는다.
		IgnoreTransportRobotForCurrentTrip(AIController);
		TryRequestWaypointRoute(nullptr, Tray->GetAtlasWorkLocation());
		return;
	}

	AStorageShelf* Shelf = Cast<AStorageShelf>(CurrentAssignment.TargetZoneOwner.Get());
	if (!Shelf)
	{
		UE_LOG(LogFactoryDispatch, Warning, TEXT("[%s] StartCurrentAssignment 실패 — TargetZoneOwner가 Tray도 Shelf도 아님"), *DisplayName);
		return;
	}

	const bool bEmit = (CurrentAssignment.ZoneType == EWorkZoneType::ShelfOutboundZone);
	const bool bZoneReserved = bEmit ? Shelf->TryReserveOutboundZone(this) : Shelf->TryReserveInboundZone(this);
	if (!bZoneReserved)
	{
		// 버그 수정 — Tray 분기와 동일한 이유로 재시도 추가(방치되면 CurrentAssignment가 영구 미아가 됨).
		UE_LOG(LogFactoryDispatch, Log, TEXT("[%s] StartCurrentAssignment 대기 — %s의 %s이 만석, %.1f초 후 재시도"),
			*DisplayName, *Shelf->GetName(), bEmit ? TEXT("OutboundZone") : TEXT("InboundZone"), ZoneRetryIntervalSeconds);
		GetWorldTimerManager().SetTimer(StartAssignmentRetryTimerHandle, this, &AFactoryAtlasRobot::StartCurrentAssignment, ZoneRetryIntervalSeconds, false);
		return;
	}

	// 버그 수정 — 층(Z)과 무관하게 슬롯의 (X,Y) 위치로 아틀라스와 배송로봇이 직접 만난다.
	// 별도의 스테이징 지점을 거치지 않으므로 Inbound/Outbound 모두 동일하게 슬롯 위치로 바로 이동한다.
	if (!PopNextReservedSlot())
	{
		UE_LOG(LogFactoryDispatch, Warning, TEXT("[%s] StartCurrentAssignment 실패 — %s에 ReservedSlots가 비어있음(생성 시점 예약 로직 확인 필요)"), *DisplayName, *Shelf->GetName());
		if (bEmit)
		{
			Shelf->ReleaseOutboundZone(this);
		}
		else
		{
			Shelf->ReleaseInboundZone(this);
		}
		return;
	}

	const FVector Destination = Shelf->GetAtlasWorkLocation(PendingSlotReservation.FloorIndex, PendingSlotReservation.SlotIndex, CurrentAssignment.ZoneType);

	IgnoreTransportRobotForCurrentTrip(AIController);

	// 버그 수정 — Docs/08_Navigation.md §8-B: 공용 백본으로 구역 경계까지 접근한 뒤 자유 이동(§8-A)으로
	// 전환해야 하는데, 이 웨이포인트 요청 자체가 빠져 있어 대기실/공용 웨이포인트를 무시하고 항상 마커로
	// 직행했다. 구역마다 사람이 미리 지정해둔 고정 진입 웨이포인트 대신, 목표 마커(Destination)에 가장
	// 가깝고 실제로 도달 가능한 웨이포인트를 매번 동적으로 찾는다.
	TryRequestWaypointRoute(nullptr, Destination);
}

AFactoryTransportRobot* AFactoryAtlasRobot::FindWaitingTransportRobot(const FGuid& TripTaskID, bool bNeedsPayload) const
{
	// 버그 수정 — 거리 반경으로 "근처의 아무 로봇"을 추정 매칭하던 방식은 반경 튜닝값에 따라 계속
	// 어긋났다(가까이 있어도 반경 밖, 혹은 다른 트립의 로봇과 오매칭될 위험). 이 트립을 실제로 맡은
	// 로봇(CurrentTask.TaskID 일치)을 정확히 짚고, 그 로봇이 도착(Working) + 짐 보유 상태까지
	// 기대와 일치할 때만 반환한다.
	if (!TripTaskID.IsValid())
	{
		return nullptr;
	}

	// 성능 수정(v1.0.0 정리) — OnWorkingTick이 1초마다 부르는 경로라 월드 전체 스캔 대신 레지스트리를 쓴다.
	UOutboundDispatchSubsystem* Dispatch = GetWorld() ? GetWorld()->GetSubsystem<UOutboundDispatchSubsystem>() : nullptr;
	if (!Dispatch)
	{
		UE_LOG(LogFactoryDispatch, Warning, TEXT("[%s] FindWaitingTransportRobot 실패 — UOutboundDispatchSubsystem을 못 찾음"), *DisplayName);
		return nullptr;
	}

	for (const TWeakObjectPtr<AFactoryTransportRobot>& RobotPtr : Dispatch->GetTransportRobots())
	{
		AFactoryTransportRobot* Robot = RobotPtr.Get();
		if (!Robot || Robot->CurrentTask.TaskID != TripTaskID)
		{
			continue;
		}

		if (Robot->CurrentState != EAgentState::Working)
		{
			UE_LOG(LogFactoryDispatch, Warning, TEXT("[%s] FindWaitingTransportRobot 대기 — 트립(%s) 담당 %s가 아직 도착하지 않음(CurrentState=%d)"),
				*DisplayName, *TripTaskID.ToString(), *Robot->DisplayName, static_cast<int32>(Robot->CurrentState));
			return nullptr;
		}

		if ((Robot->PayloadItem != nullptr) != bNeedsPayload)
		{
			UE_LOG(LogFactoryDispatch, Warning, TEXT("[%s] FindWaitingTransportRobot 대기 — 트립(%s) 담당 %s의 짐 보유 상태가 기대(%s)와 다름"),
				*DisplayName, *TripTaskID.ToString(), *Robot->DisplayName, bNeedsPayload ? TEXT("true") : TEXT("false"));
			return nullptr;
		}

		return Robot;
	}

	// 이 트립을 맡을 배송로봇이 아직 배정되지 않음(PendingTransportTasks 대기 중) — 유휴 로봇이 생기면 자연히 해소된다.
	UE_LOG(LogFactoryDispatch, Warning, TEXT("[%s] FindWaitingTransportRobot 대기 — 트립(%s)을 맡은 배송로봇이 아직 배정되지 않음"),
		*DisplayName, *TripTaskID.ToString());
	return nullptr;
}

AFactoryTransportRobot* AFactoryAtlasRobot::FindTransportRobotForTrip(const FGuid& TripTaskID) const
{
	if (!TripTaskID.IsValid())
	{
		return nullptr;
	}

	// 성능 수정(v1.0.0 정리) — GetCurrentTripPartner() 경유로 안전 트레이스가 에이전트마다 1초에 두 번
	// 부르는 최다 호출 경로였다. 월드 전체 스캔 대신 레지스트리를 순회한다.
	UOutboundDispatchSubsystem* Dispatch = GetWorld() ? GetWorld()->GetSubsystem<UOutboundDispatchSubsystem>() : nullptr;
	if (!Dispatch)
	{
		return nullptr;
	}

	for (const TWeakObjectPtr<AFactoryTransportRobot>& RobotPtr : Dispatch->GetTransportRobots())
	{
		AFactoryTransportRobot* Robot = RobotPtr.Get();
		if (Robot && Robot->CurrentTask.TaskID == TripTaskID)
		{
			return Robot;
		}
	}

	return nullptr;
}

AFactoryAgentBase* AFactoryAtlasRobot::GetCurrentTripPartner() const
{
	if (!PendingSlotReservation.bIsValid)
	{
		return nullptr;
	}
	return FindTransportRobotForTrip(PendingSlotReservation.TripTaskID);
}

bool AFactoryAtlasRobot::TryHandleFinalHopBrokenBlock(AFactoryAgentBase* BrokenAgent)
{
	AStorageShelf* Shelf = Cast<AStorageShelf>(CurrentAssignment.TargetZoneOwner.Get());
	if (!Shelf || !PendingSlotReservation.bIsValid)
	{
		// 선반 접근이 아니거나(트레이 등, 대안 칸 개념이 없음) 진행 중인 슬롯 정보가 없음 — 기본 Pause로 처리.
		return false;
	}

	const bool bWasInbound = (CurrentAssignment.ZoneType == EWorkZoneType::ShelfInboundZone);
	int32 NewFloorIndex = 0;
	int32 NewSlotIndex = 0;
	ALogisticsItem* UnusedItem = nullptr;

	// 버그 수정(사용자 지시) — 반드시 대체 칸을 먼저 확보한 뒤에만 원래 칸을 반납한다. 순서를 바꾸면
	// (반납부터) 그 사이 다른 입고 작업이 이 칸을 채가서 결국 대체 칸도, 원래 칸도 잃을 수 있다.
	const bool bFoundAlternative = bWasInbound
		? Shelf->TryReserveEmptySlot(NewFloorIndex, NewSlotIndex)
		: Shelf->TryReserveOldestOccupiedSlot(NewFloorIndex, NewSlotIndex, UnusedItem);

	if (!bFoundAlternative)
	{
		UE_LOG(LogFactoryDispatch, Warning, TEXT("[%s] 선반(%s) 정비 중인 NPC(%s)가 접근을 막았지만 대체 칸이 없음 — 수리 종료까지 대기"),
			*DisplayName, *Shelf->GetName(), *BrokenAgent->DisplayName);
		return false;
	}

	UE_LOG(LogFactoryDispatch, Warning, TEXT("[%s] 선반(%s) 정비 중인 NPC(%s)가 (Floor=%d,Slot=%d) 접근을 막아 (Floor=%d,Slot=%d)로 재할당"),
		*DisplayName, *Shelf->GetName(), *BrokenAgent->DisplayName, PendingSlotReservation.FloorIndex, PendingSlotReservation.SlotIndex, NewFloorIndex, NewSlotIndex);

	Shelf->ReleaseSlotReservation(PendingSlotReservation.FloorIndex, PendingSlotReservation.SlotIndex, bWasInbound);

	// 짝 배송로봇도 같은 트립이니 물리적으로 같은 칸에서 만나야 핸드오프가 성립한다 — 같이 갱신.
	if (AFactoryTransportRobot* Partner = FindTransportRobotForTrip(PendingSlotReservation.TripTaskID))
	{
		Partner->RetargetCurrentTaskSlot(NewFloorIndex, NewSlotIndex);
	}

	// 이번에 막힌 슬롯만 새 좌표로 바꿔 맨 앞에 다시 끼워넣는다 — CurrentAssignment.ReservedSlots엔
	// PopNextReservedSlot이 이미 이번 트립을 꺼내간 뒤라 "아직 손 안 댄 미래 트립들"만 남아있으므로,
	// 그건 그대로 보존해야 한다(다중 트립 배정 도중이면 나머지 트립을 잃으면 안 됨).
	FStationAssignment RequeueTarget = CurrentAssignment;
	FReservedSlotEntry NewEntry;
	NewEntry.SlotCoord = FIntPoint(NewFloorIndex, NewSlotIndex);
	NewEntry.TripTaskID = PendingSlotReservation.TripTaskID;
	RequeueTarget.ReservedSlots.Insert(NewEntry, 0);

	UOutboundDispatchSubsystem* Dispatch = GetWorld() ? GetWorld()->GetSubsystem<UOutboundDispatchSubsystem>() : nullptr;
	if (Dispatch)
	{
		// ActiveStationAssignments에 남아있는 원본 항목을 제거(방치되면 유령 배정이 된다) — 재큐잉이
		// 그 자리를 새 AssignmentID로 대신한다.
		Dispatch->OnStationAssignmentCompleted(CurrentAssignment.AssignmentID);
		Dispatch->RequeueStationAssignment(RequeueTarget);
	}

	AbandonAnyActiveWaypointRoute();
	CurrentAssignment = FStationAssignment();
	PendingSlotReservation = FPendingSlotReservation();
	ResetCurrentLegProgress();
	SetState(EAgentState::Idle);

	// 버그 수정 — 방금 재큐잉한 배정을 같은 콜스택 안에서 동기적으로 다시 스윕하면(과거 실제 재현된
	// 스택 오버플로우와 동일 구조) 위험하다. 다음 틱으로 미룬다.
	if (Dispatch)
	{
		if (UWorld* World = GetWorld())
		{
			World->GetTimerManager().SetTimerForNextTick(FTimerDelegate::CreateUObject(Dispatch, &UOutboundDispatchSubsystem::TryDispatchIdleAgents));
		}
	}

	return true;
}

void AFactoryAtlasRobot::IgnoreTransportRobotForCurrentTrip(AFactoryAIController* AIController)
{
	if (!AIController || !PendingSlotReservation.bIsValid)
	{
		return;
	}

	if (AFactoryTransportRobot* Robot = FindTransportRobotForTrip(PendingSlotReservation.TripTaskID))
	{
		AIController->SetAvoidanceIgnoreActor(Robot, true);
	}
}

void AFactoryAtlasRobot::ClearTransportRobotIgnore(AFactoryTransportRobot* Robot)
{
	if (!Robot)
	{
		return;
	}

	if (AFactoryAIController* AIController = Cast<AFactoryAIController>(GetController()))
	{
		AIController->SetAvoidanceIgnoreActor(Robot, false);
	}
}

void AFactoryAtlasRobot::ContinueShelfAssignment()
{
	// 버그 수정 — 아틀라스와 배송로봇은 별도 스테이징 지점이 아니라 슬롯의 (X,Y) 위치에서 직접 만난다.
	// PendingSlotReservation은 이 leg가 완전히 끝날 때까지(양쪽 절반 모두) TransferItem이 지우지 않고
	// 여기서만 PopNextReservedSlot으로 갱신하므로, 재시도 중에도 안전하게 같은 슬롯 좌표를 계속 쓸 수 있다.
	AFactoryAIController* AIController = Cast<AFactoryAIController>(GetController());
	AStorageShelf* Shelf = Cast<AStorageShelf>(CurrentAssignment.TargetZoneOwner.Get());
	if (!AIController || !Shelf || !PendingSlotReservation.bIsValid)
	{
		UE_LOG(LogFactoryDispatch, Warning, TEXT("[%s] ContinueShelfAssignment 중단 — AIController=%s, Shelf=%s, PendingSlotReservation.bIsValid=%s"),
			*DisplayName, AIController ? TEXT("있음") : TEXT("없음"), Shelf ? TEXT("있음") : TEXT("없음"), PendingSlotReservation.bIsValid ? TEXT("true") : TEXT("false"));
		return;
	}

	if (!EnsureAtWorkLocationOrReapproach())
	{
		return;
	}

	const bool bEmit = (CurrentAssignment.ZoneType == EWorkZoneType::ShelfOutboundZone);
	const FGuid TripTaskID = PendingSlotReservation.TripTaskID;

	if (bEmit)
	{
		// 버그 수정(사용자 리포트, 2026-07-26) — HeldItem만으로 "아직 안 집음"을 판단하면, 건네주기가
		// GrabContact 시점에 완료돼 HeldItem이 다시 비워진 뒤 재진입할 때 이걸 "아직 안 집음"으로
		// 착각해 이미 빈 슬롯을 다시 집으려 시도한다. bHasGrabbedForCurrentLeg로 이 leg에서 이미
		// 집었는지 별도 추적.
		if (!HeldItem && !bHasGrabbedForCurrentLeg)
		{
			if (!TransferItem(Shelf, nullptr) || !HeldItem)
			{
				return;
			}
		}
		bHasGrabbedForCurrentLeg = true;

		// 버그 수정(사용자 리포트, 2026-08-04) — 아래 "인계 절반"도 집기와 대칭으로 leg당 한 번만 시도한다.
		// 예전엔 매 틱 TransferItem을 다시 불렀는데, GrabContact로 HeldItem이 비워진 뒤의 재호출은
		// TransferItem 입장에서 "손에 아무것도 없음"이라 항상 실패했다. 그 실패가 leg 완료 블록보다
		// 먼저 return을 태워 OnAssignmentExhausted에 영원히 도달하지 못했다(bHasDeliveredForCurrentLeg 주석 참고).
		if (!bHasDeliveredForCurrentLeg)
		{
			AFactoryTransportRobot* Robot = FindWaitingTransportRobot(TripTaskID, false);
			if (!Robot)
			{
				return;
			}

			if (!TransferItem(nullptr, Robot))
			{
				return;
			}
			bHasDeliveredForCurrentLeg = true;
			ClearTransportRobotIgnore(Robot);
		}
	}
	else // receive (ShelfInboundZone)
	{
		if (!HeldItem && !bHasGrabbedForCurrentLeg)
		{
			AFactoryTransportRobot* Robot = FindWaitingTransportRobot(TripTaskID, true);
			if (!Robot)
			{
				return;
			}

			if (!TransferItem(Robot, nullptr) || !HeldItem)
			{
				return;
			}
			ClearTransportRobotIgnore(Robot);
		}
		bHasGrabbedForCurrentLeg = true;

		if (!bHasDeliveredForCurrentLeg)
		{
			if (!TransferItem(nullptr, Shelf))
			{
				return;
			}
			bHasDeliveredForCurrentLeg = true;
		}
	}

	// 버그 수정(사용자 리포트, 2026-07-26) — TransferItem은 시각 완료(GrabContact) 전에도 장부 처리가
	// 끝나면 즉시 true를 반환한다. HeldItem이 실제로 비워질 때까지(=몽타주가 GrabContact에 도달해
	// DetachHeldItem이 실행될 때까지) 기다리지 않으면, 애니메이션이 막 시작됐는데 벌써 다음 슬롯 이동/
	// 상태 전환을 해버려 몽타주가 재생될 틈도 없이 끊기는 것처럼 보인다. 여기까지 왔으면 인계 자체는
	// 이미 성공했으므로(위 플래그), 순수하게 시각 완료만 기다리는 지점이다.
	if (HeldItem)
	{
		return;
	}

	// 버그 수정(사용자 리포트, 2026-08-05) — HeldItem이 비는 시점은 GrabContact, 즉 몽타주의 **중간**이다
	// (거기서 재생 방향이 뒤집혀 팔을 당겨오는 절반이 남아 있다). 그것만 기다리면 팔이 아직 뻗은 상태로
	// 다음 웨이포인트를 향해 출발해버린다. 그랩 동작 전체가 끝날 때까지(bIsReachingForItem 해제 =
	// 몽타주 왕복 길이만큼 유지되는 IK 홀드) 기다린다. 재시도 틱이 계속 돌므로 해제되면 자연히 진행된다.
	if (bIsReachingForItem)
	{
		return;
	}

	// 이번 슬롯의 leg 완료 — 남은 슬롯이 있으면 그 위치로, 없으면(RemainingCount<=0) 배정 종료.
	ResetCurrentLegProgress();
	if (CurrentAssignment.RemainingCount > 0 && PopNextReservedSlot())
	{
		// 버그 수정(사용자 리포트) — 같은 배정 안에서 다음 슬롯으로 넘어가는 이 지점이 예전부터
		// RequestMoveWithFilter로 그래프를 아예 안 타는 순수 직행이었다(같은 선반이라 거리가 짧다는
		// 전제). 두 슬롯이 선반 위에서 멀리 떨어져 있으면(다른 층/칸) 근처 웨이포인트를 무시하고
		// 목표 슬롯 근처로 곧장 이동하는 것처럼 보였다 — StartCurrentAssignment와 동일하게
		// TryRequestWaypointRoute로 통일. SetState(Moving)도 StartCurrentAssignment와 동일하게 호출
		// 전에 미리 반영 — TryRequestWaypointRoute는 실패(경로 없음/첫 홉 예약 경합) 분기에서 상태를
		// 안 건드리므로, 여기서 먼저 안 해두면 재시도 대기 중에 CurrentState가 Working에 눌러붙어
		// OnWorkingTick이 계속 ContinueShelfAssignment를 불러 PopNextReservedSlot을 중복 호출한다.
		IgnoreTransportRobotForCurrentTrip(AIController);
		SetState(EAgentState::Moving);
		TryRequestWaypointRoute(nullptr, Shelf->GetAtlasWorkLocation(PendingSlotReservation.FloorIndex, PendingSlotReservation.SlotIndex, CurrentAssignment.ZoneType));
	}
	else
	{
		OnAssignmentExhausted();
	}
}

void AFactoryAtlasRobot::ContinueTrayAssignment()
{
	AHorizontalTray* Tray = Cast<AHorizontalTray>(CurrentAssignment.TargetZoneOwner.Get());
	if (!Tray || !PendingSlotReservation.bIsValid)
	{
		UE_LOG(LogFactoryDispatch, Warning, TEXT("[%s] ContinueTrayAssignment 중단 — Tray=%s, PendingSlotReservation.bIsValid=%s"),
			*DisplayName, Tray ? TEXT("있음") : TEXT("없음"), PendingSlotReservation.bIsValid ? TEXT("true") : TEXT("false"));
		return;
	}

	if (!EnsureAtWorkLocationOrReapproach())
	{
		return;
	}

	const bool bEmit = (Tray->Direction == ETrayDirection::Inbound);
	const FGuid TripTaskID = PendingSlotReservation.TripTaskID;

	if (bEmit)
	{
		// 버그 수정(사용자 리포트, 2026-07-26) — ContinueShelfAssignment와 동일한 이유로
		// bHasGrabbedForCurrentLeg를 HeldItem과 별도로 확인(재진입 시 이미 빈 슬롯을 다시 집으려는
		// 시도 방지).
		if (!HeldItem && !bHasGrabbedForCurrentLeg)
		{
			// 컨베이어가 끝(End)까지 다 이동해서 멈춘 뒤에만 집는다 — 아직 이동 중이면 다음 재시도 때 다시 확인.
			if (!Tray->bIsHaltedAtEnd)
			{
				return;
			}

			if (!TransferItem(Tray, nullptr) || !HeldItem)
			{
				return;
			}
		}
		bHasGrabbedForCurrentLeg = true;

		// 버그 수정(사용자 리포트, 2026-08-04) — ContinueShelfAssignment와 동일한 이유로 인계 절반도
		// leg당 한 번만 시도한다(bHasDeliveredForCurrentLeg 주석 참고).
		if (!bHasDeliveredForCurrentLeg)
		{
			AFactoryTransportRobot* Robot = FindWaitingTransportRobot(TripTaskID, false);
			if (!Robot)
			{
				return;
			}

			if (!TransferItem(nullptr, Robot))
			{
				return;
			}
			bHasDeliveredForCurrentLeg = true;
			ClearTransportRobotIgnore(Robot);
		}
	}
	else
	{
		if (!HeldItem && !bHasGrabbedForCurrentLeg)
		{
			AFactoryTransportRobot* Robot = FindWaitingTransportRobot(TripTaskID, true);
			if (!Robot)
			{
				return;
			}

			if (!TransferItem(Robot, nullptr) || !HeldItem)
			{
				return;
			}
			ClearTransportRobotIgnore(Robot);
		}
		bHasGrabbedForCurrentLeg = true;

		if (!bHasDeliveredForCurrentLeg)
		{
			if (!TransferItem(nullptr, Tray))
			{
				return;
			}
			bHasDeliveredForCurrentLeg = true;
		}
	}

	// 시각 완료(GrabContact가 HeldItem을 비움) 대기 — ContinueShelfAssignment와 동일.
	if (HeldItem)
	{
		return;
	}

	// 그랩 동작 전체 완료 대기 — ContinueShelfAssignment와 동일한 이유(그쪽 주석 참고).
	if (bIsReachingForItem)
	{
		return;
	}

	// 이번 트립 종료 — 다음 트립이 남아있으면(RemainingCount는 TransferItem이 이미 감소시킴) 새
	// TripTaskID만 꺼내고 위치는 그대로 머문다(Tray는 슬롯 이동이 없음). 없으면 배정을 종료한다.
	ResetCurrentLegProgress();
	if (CurrentAssignment.RemainingCount > 0 && PopNextReservedSlot())
	{
		if (AFactoryAIController* AIController = Cast<AFactoryAIController>(GetController()))
		{
			IgnoreTransportRobotForCurrentTrip(AIController);
		}
		return;
	}

	OnAssignmentExhausted();
}

void AFactoryAtlasRobot::OnAssignmentExhausted()
{
	if (AStorageShelf* Shelf = Cast<AStorageShelf>(CurrentAssignment.TargetZoneOwner.Get()))
	{
		if (CurrentAssignment.ZoneType == EWorkZoneType::ShelfInboundZone)
		{
			Shelf->ReleaseInboundZone(this);
		}
		else if (CurrentAssignment.ZoneType == EWorkZoneType::ShelfOutboundZone)
		{
			Shelf->ReleaseOutboundZone(this);
		}
	}
	else if (AHorizontalTray* Tray = Cast<AHorizontalTray>(CurrentAssignment.TargetZoneOwner.Get()))
	{
		Tray->ReleaseWorkZone();
	}

	const FGuid CompletedAssignmentID = CurrentAssignment.AssignmentID;

	SetState(EAgentState::Idle);
	OnTaskCompleted();

	UOutboundDispatchSubsystem* Dispatch = GetWorld()->GetSubsystem<UOutboundDispatchSubsystem>();
	if (Dispatch)
	{
		Dispatch->OnStationAssignmentCompleted(CompletedAssignmentID);
	}

	CurrentAssignment = FStationAssignment();
	PendingSlotReservation = FPendingSlotReservation();
	ResetCurrentLegProgress();

	// 유휴 전환 즉시 재배정을 시도한다. 자기 자신만 재시도하면, 방금 반납한 존을 노리며 대기 중이던
	// 다른 아틀라스가 여전히 놓칠 수 있어(IsZoneOccupied 체크로 건너뛰어져 있던 배정) 전체 스윕으로 처리한다.
	if (Dispatch)
	{
		Dispatch->TryDispatchIdleAgents();
	}
}

void AFactoryAtlasRobot::OnTaskCompleted()
{
	OperationCount += OperationCountPerTask;

	if (OperationCount < MaintenanceThreshold)
	{
		return;
	}

	if (UGameInstance* GI = GetGameInstance())
	{
		if (UFactoryEventBusSubsystem* EventBus = GI->GetSubsystem<UFactoryEventBusSubsystem>())
		{
			FAnomalyEvent Event;
			Event.Timestamp = FDateTime::UtcNow();
			Event.LogID = FGuid::NewGuid();
			Event.Severity = EEventSeverity::Warning;
			Event.ActorID = AgentID;
			Event.ActorType = AgentType;
			Event.AnomalyCode = TEXT("Code:003");
			Event.Location = GetActorLocation();
			Event.RiskValue = ComputeCurrentBreakdownChance();
			EventBus->PublishAnomaly(Event);
		}
	}
}

void AFactoryAtlasRobot::ClearIKReachFlag()
{
	bIsReachingForItem = false;
}

FRotator AFactoryAtlasRobot::GetCarriedItemLevelRotation() const
{
	// 헤더 주석 참고 — 상자를 지면과 수평으로 유지(Pitch/Roll=0)하되 몸통 방향은 따라간다(Yaw).
	return FRotator(0.f, GetActorRotation().Yaw, 0.f);
}

FRotator AFactoryAtlasRobot::BuildLevelledHandRotation(FName YawSourceBone, const FRotator& HandOffset) const
{
	// 버그 수정(사용자 리포트, 2026-08-05) — 수평 유지에 필요한 건 Pitch/Roll을 0으로 만드는 것뿐이다.
	// 예전엔 Yaw까지 액터 Yaw로 강제해 애니메이션이 만든 팔 방향을 버렸고, 그래서 팔이 어디를 향하든
	// 손만 몸통 정면을 보게 돼 손목이 꺾였다. 이제 Yaw는 팔이 실제로 향하는 방향을 그대로 쓴다.
	const USkeletalMeshComponent* SkeletalMesh = GetMesh();
	if (!SkeletalMesh || !SkeletalMesh->DoesSocketExist(YawSourceBone))
	{
		UE_LOG(LogFactoryDispatch, Warning, TEXT("[%s] 손목 수평 계산 — 기준 본(%s)을 찾지 못해 액터 Yaw로 대체"),
			*DisplayName, *YawSourceBone.ToString());
		return FRotator(GetCarriedItemLevelRotation().Quaternion() * HandOffset.Quaternion());
	}

	const FRotator SourceWorldRotation = SkeletalMesh->GetSocketRotation(YawSourceBone);
	const FRotator LevelledRotation(0.f, SourceWorldRotation.Yaw, 0.f);

	// 수평 회전을 먼저 잡고, 그 로컬 축 기준으로 손별 오프셋을 얹는다(쿼터니언 곱의 우측 항이
	// 좌측 항의 로컬 공간에서 적용된다).
	return FRotator(LevelledRotation.Quaternion() * HandOffset.Quaternion());
}

FRotator AFactoryAtlasRobot::GetCarriedItemRightHandRotation() const
{
	return BuildLevelledHandRotation(RightHandYawSourceBone, CarriedItemRightHandRotationOffset);
}

FRotator AFactoryAtlasRobot::GetCarriedItemLeftHandRotation() const
{
	return BuildLevelledHandRotation(LeftHandYawSourceBone, CarriedItemLeftHandRotationOffset);
}

bool AFactoryAtlasRobot::EnsureAtWorkLocationOrReapproach()
{
	// 사용자 리포트(2026-08-05~06) — 작업 지점에 도착하지 않았는데 그랩이 트리거되는 사례가 있었다.
	// 판정 자체는 TransferItem 안에 있었지만 거기서는 거부밖에 못 해서, 회피에 밀려 지점을 벗어나면
	// 복구 없이 그대로 굳었다. 여기서는 재접근까지 책임진다.
	const AFactoryAIController* AIController = Cast<AFactoryAIController>(GetController());
	if (AIController && AIController->GetMoveStatus() == EPathFollowingStatus::Moving)
	{
		// 이동 중 — 도착하면 OnArrivedAtDestination이 정상 경로로 다시 태우므로 재접근을 걸 필요가 없다.
		// 정상 흐름이면 이동 중엔 CurrentState가 Moving이라 OnWorkingTick 자체가 안 돈다. 여기 걸렸다는
		// 것은 Working인 채로 경로가 발급됐다는 뜻이므로 원인 규명용으로 Warning을 남긴다(미해결).
		UE_LOG(LogFactoryDispatch, Warning,
			TEXT("[%s] 작업 시작 보류 — 아직 이동 중(CurrentState=%d, TravelPhase=%d). 도착 후 재시도한다"),
			*DisplayName, static_cast<int32>(CurrentState), static_cast<int32>(GetTravelPhase()));
		return false;
	}

	FVector ExpectedWorkLocation;
	if (!TryGetAtlasWorkLocation(ExpectedWorkLocation))
	{
		// 산출 불가(사유 로그는 TryGetAtlasWorkLocation이 남긴다) — 검증을 건너뛰고 기존 흐름을 유지한다.
		return true;
	}

	const float DistanceToWorkLocation = FVector::Dist2D(GetActorLocation(), ExpectedWorkLocation);
	if (DistanceToWorkLocation <= GrabWorkLocationToleranceRadius)
	{
		return true;
	}

	UE_LOG(LogFactoryDispatch, Warning,
		TEXT("[%s] 작업 지점에서 %.1f 이탈(허용 %.1f) — 재접근 요청. 현재=%s, 작업지점=%s"),
		*DisplayName, DistanceToWorkLocation, GrabWorkLocationToleranceRadius,
		*GetActorLocation().ToString(), *ExpectedWorkLocation.ToString());

	// Moving으로 내려야 OnWorkingTick이 멈춘다 — 안 그러면 ZoneRetryIntervalSeconds마다 경로를 중복
	// 발급한다. 도착하면 OnArrivedAtDestination이 다시 Working으로 올려 여기서부터 이어진다.
	SetState(EAgentState::Moving);
	TryRequestWaypointRoute(nullptr, ExpectedWorkLocation);
	return false;
}

bool AFactoryAtlasRobot::TryGetAtlasWorkLocation(FVector& OutLocation) const
{
	if (const AHorizontalTray* Tray = Cast<AHorizontalTray>(CurrentAssignment.TargetZoneOwner.Get()))
	{
		OutLocation = Tray->GetAtlasWorkLocation();
		return true;
	}

	if (const AStorageShelf* Shelf = Cast<AStorageShelf>(CurrentAssignment.TargetZoneOwner.Get()))
	{
		if (!PendingSlotReservation.bIsValid)
		{
			// 슬롯 정보가 없으면 어느 지점에 서 있어야 하는지 특정할 수 없다 — 위치 검증을 건너뛴다
			// (호출부의 다른 가드가 이 상태를 이미 걸러낸다).
			UE_LOG(LogFactoryDispatch, Log, TEXT("[%s] 작업 지점 위치 검증 생략 — 선반 접근인데 진행 중인 슬롯 정보가 없음"), *DisplayName);
			return false;
		}
		OutLocation = Shelf->GetAtlasWorkLocation(PendingSlotReservation.FloorIndex, PendingSlotReservation.SlotIndex, CurrentAssignment.ZoneType);
		return true;
	}

	UE_LOG(LogFactoryDispatch, Log, TEXT("[%s] 작업 지점 위치 검증 생략 — TargetZoneOwner가 Tray도 Shelf도 아님"), *DisplayName);
	return false;
}

bool AFactoryAtlasRobot::TryGetWorkMarkerLocation(FVector& OutLocation) const
{
	if (const AHorizontalTray* Tray = Cast<AHorizontalTray>(CurrentAssignment.TargetZoneOwner.Get()))
	{
		if (!Tray->ItemEndMarker)
		{
			UE_LOG(LogFactoryDispatch, Warning, TEXT("[%s] 작업 마커 위치 확인 실패 — %s에 ItemEndMarker가 없음"), *DisplayName, *Tray->GetName());
			return false;
		}
		OutLocation = Tray->ItemEndMarker->GetComponentLocation();
		return true;
	}

	if (const AStorageShelf* Shelf = Cast<AStorageShelf>(CurrentAssignment.TargetZoneOwner.Get()))
	{
		if (!PendingSlotReservation.bIsValid)
		{
			UE_LOG(LogFactoryDispatch, Warning, TEXT("[%s] 작업 마커 위치 확인 실패 — %s 접근인데 진행 중인 슬롯 정보가 없음"), *DisplayName, *Shelf->GetName());
			return false;
		}
		OutLocation = Shelf->GetSlotMarkerTransform(PendingSlotReservation.FloorIndex, PendingSlotReservation.SlotIndex).GetLocation();
		return true;
	}

	UE_LOG(LogFactoryDispatch, Warning, TEXT("[%s] 작업 마커 위치 확인 실패 — TargetZoneOwner가 Tray도 Shelf도 아님"), *DisplayName);
	return false;
}

UAnimMontage* AFactoryAtlasRobot::GetShelfGrabMontage(int32 FloorIndex) const
{
	// 버그 수정(사용자 리포트, 2026-08-06) — 예전엔 FloorIndex를 0-based로 보고 (<=0 → 1층, >=2 → 3층,
	// 나머지 → 2층)으로 갈랐다. 그런데 이 프로젝트의 Floor/SlotIndex는 레벨 마커 컨벤션을 따라 전역
	// 1-based다(AStorageShelf::ToSlotArrayIndex 주석 참고). 그래서 1층(=1)에 2층 몽타주가, 2층(=2)과
	// 3층(=3)엔 똑같이 3층 몽타주가 재생됐고 1층 몽타주는 영영 선택되지 않았다.
	switch (FloorIndex)
	{
	case 1:
		return GrabMontage_Shelf1F;
	case 2:
		return GrabMontage_Shelf2F;
	case 3:
		return GrabMontage_Shelf3F;
	default:
		break;
	}

	// AStorageShelf::NumFloors가 3에서 바뀌면 여기도 같이 늘려야 한다 — 조용히 엉뚱한 층 몽타주를
	// 재생하는 대신(그게 바로 위 버그였다) 로그로 드러낸다.
	UE_LOG(LogFactoryDispatch, Error,
		TEXT("[%s] 선반 그랩 몽타주 선택 실패 — FloorIndex=%d는 1~%d 범위 밖이다. 가장 가까운 층 몽타주로 대체"),
		*DisplayName, FloorIndex, AStorageShelf::NumFloors);
	return (FloorIndex < 1) ? GrabMontage_Shelf1F : GrabMontage_Shelf3F;
}

bool AFactoryAtlasRobot::IsContactPoseFirstGrabMontage(const UAnimMontage* Montage) const
{
	// 사용자 지시(2026-08-05) — 트레이 몽타주만 "접촉 포즈에서 시작해 당겨오는" 방향으로 제작돼 있어
	// 역재생 → 정재생 순으로 왕복한다. 선반 3종과 배송로봇용은 반대로 제작돼 정재생 → 역재생 순이다.
	return Montage != nullptr && Montage == GrabMontage_Tray;
}

void AFactoryAtlasRobot::PlayGrabMontage(UAnimMontage* Montage, const FVector& HandTargetLocation)
{
	// 사용자 지시(2026-08-05) — 아틀라스는 자기가 상호작용하는 대상(선반 슬롯 / 트레이 종점 / 배송로봇
	// 소켓)을 바라본 뒤에 작업해야 한다. HandTargetLocation이 곧 그 대상이므로 여기서 한 번에 처리하면
	// TransferItem의 6개 분기 전부가 자동으로 같은 규칙을 따른다.
	// 도착 시점의 "작업 마커 바라보기"(OnArrivedAtDestination)와 대상이 다를 수 있다 — 특히 배송로봇
	// 핸드오프는 마커 반대편이라 여기서 다시 돌아야 한다.
	const float TargetYaw = ComputeYawToFaceLocation(HandTargetLocation);
	const float YawDelta = FMath::Abs(FRotator::NormalizeAxis(TargetYaw - GetActorRotation().Yaw));
	if (YawDelta > GrabFacingYawToleranceDegrees)
	{
		UE_LOG(LogFactoryDispatch, Log, TEXT("[%s] 상호작용 대상 정렬 — %.1f도 회전 후 작업 시작(목표 %s)"),
			*DisplayName, YawDelta, *HandTargetLocation.ToString());
		PendingGrabMontage = Montage;
		PendingGrabHandTarget = HandTargetLocation;
		bHasPendingGrabMontage = true;
		BeginTurnInPlaceToFaceRotation(TargetYaw);
		return;
	}

	StartGrabMontage(Montage, HandTargetLocation);
}

void AFactoryAtlasRobot::Tick(float DeltaTime)
{
	Super::Tick(DeltaTime);

	// 손목은 "지면과 수평"만 유지하고 방향은 몸을 따라간다 — 월드 방향에 고정되면 몸이 도는 순간
	// 손목이 꺾인다(헤더 CurrentIKHandRotation 주석 참고).
	CurrentIKHandRotation = FRotator(0.f, GetActorRotation().Yaw, 0.f);

	// 사용자 지시(2026-08-05) — 들고 있는 상자에는 아무 처리도 하지 않는다. 소켓에 부착돼 있으니
	// 서드퍼슨 캐릭터 손에 붙인 총과 똑같이 손을 따라다니면 그만이고, 상자 쪽에서 손/소켓 Transform에
	// 영향을 주는 순간 손목이 꺾인다. 한때 여기서 상자 회전을 매 프레임 수평으로 되돌렸으나 그게 바로
	// 그 간섭이라 제거했다.
}
void AFactoryAtlasRobot::OnTurnInPlaceCompleted()
{
	if (!bHasPendingGrabMontage)
	{
		// 이동 전 정렬 회전 등 그랩과 무관한 회전 — 정상 경로다.
		return;
	}

	UAnimMontage* Montage = PendingGrabMontage;
	const FVector HandTargetLocation = PendingGrabHandTarget;
	PendingGrabMontage = nullptr;
	bHasPendingGrabMontage = false;

	UE_LOG(LogFactoryDispatch, Log, TEXT("[%s] 상호작용 대상 정렬 완료 — 그랩 시작"), *DisplayName);
	StartGrabMontage(Montage, HandTargetLocation);
}

void AFactoryAtlasRobot::StartGrabMontage(UAnimMontage* Montage, const FVector& HandTargetLocation)
{
	CurrentIKHandTarget = HandTargetLocation;

	// CurrentIKHandRotation은 여기서 스냅샷하지 않는다 — Tick이 매 프레임 액터 Yaw를 따라가게 갱신한다
	// (버그 수정, 2026-08-05 — 헤더 주석 참고). 이 함수는 회전이 이미 끝난 뒤에만 호출되므로 그 시점의
	// 액터 Yaw가 곧 대상 방향이다.
	bIsReachingForItem = true;

	// 버그 수정(사용자 지시) — 몽타주가 지정돼 있으면 그 실제 길이만큼, 없으면(아직 애셋 미제작)
	// 기존 IKReachHoldSeconds만큼 bIsReachingForItem을 유지한다(하위 호환).
	float HoldSeconds = IKReachHoldSeconds;
	if (Montage)
	{
		if (UAnimInstance* AnimInstance = GetMesh() ? GetMesh()->GetAnimInstance() : nullptr)
		{
			// 블렌드 인 시간은 각 몽타주 애셋의 Blend In을 그대로 쓴다(사용자 지시, 2026-08-04) —
			// 필요한 값이 몽타주마다 달라(1층 선반의 큰 앉기 동작 vs 트레이의 작은 동작) C++에서
			// 일괄 통제하지 않고 애셋별로 직접 조정한다.
			//
			// 그랩 애니메이션은 편도로만 제작하고, 접촉 지점(GrabContact Notify)에서 재생 방향을 뒤집어
			// "물품을 향해 팔 내밀기 → 잡기 → 당겨오기"를 왕복 한 번으로 완성한다(부착 시점 = 방향 전환 시점).
			// 접촉 포즈가 타임라인의 어느 끝에 있는지는 애셋마다 다르므로(IsContactPoseFirstGrabMontage),
			// 시작 위치와 초기 방향을 그에 맞춰 정한다 — 접촉이 프레임 0이면 끝에서 역방향으로,
			// 접촉이 마지막 프레임이면 0에서 정방향으로 출발한다.
			const float PlayRate = FMath::Max(GrabMontagePlayRate, KINDA_SMALL_NUMBER);
			const float MontageLength = Montage->GetPlayLength();
			const bool bContactPoseFirst = IsContactPoseFirstGrabMontage(Montage);
			const float PlayedLength = AnimInstance->Montage_Play(
				Montage,
				bContactPoseFirst ? -PlayRate : PlayRate,
				EMontagePlayReturnType::MontageLength,
				bContactPoseFirst ? MontageLength : 0.f);
			if (PlayedLength > 0.f)
			{
				// 왕복(시작단→접촉→시작단)이라 편도 길이의 약 2배가 소요된다.
				HoldSeconds = (MontageLength * 2.f) / PlayRate;
			}
		}
	}
	else
	{
		// 버그 수정(사용자 지시) — 몽타주가 없으면(에셋 미제작) GrabContact Notify가 영영 안 뜨므로,
		// 보류해둔 시각 처리를 여기서 즉시 실행해 몽타주 도입 전의 "즉시 처리" 동작을 그대로 보존한다.
		HandleGrabContactReached();
	}

	GetWorldTimerManager().SetTimer(IKReachTimerHandle, this, &AFactoryAtlasRobot::ClearIKReachFlag, HoldSeconds, false);
}

void AFactoryAtlasRobot::OnMontageNotifyBegin(FName NotifyName, const FBranchingPointNotifyPayload& BranchingPointPayload)
{
	// 디버그 편의(사용자 리포트, 2026-07-26) — 이름 일치 여부와 무관하게, 이 함수 자체에 뭐라도 도달하는지
	// 먼저 확인. 이 로그조차 안 뜨면 바인딩이 진짜 안 걸린 것(BindMontageNotifyDelegate 로그와 같이 확인),
	// 뜨는데 이름이 GrabContactNotifyName(기본 "GrabContact")과 다르면 몽타주 쪽 Notify 이름 불일치.
	UE_LOG(LogFactoryDispatch, Log, TEXT("[%s] OnMontageNotifyBegin 도달 — NotifyName=%s, GrabContactNotifyName=%s"),
		*DisplayName, *NotifyName.ToString(), *GrabContactNotifyName.ToString());

	if (NotifyName == GrabContactNotifyName)
	{
		UE_LOG(LogFactoryDispatch, Log, TEXT("[%s] GrabContact Notify 도달"), *DisplayName);
		HandleGrabContactReached();
	}
}

void AFactoryAtlasRobot::HandleGrabContactReached()
{
	// 사용자 지시(2026-07-26) — 보류해둔 시각 부착/해제를 손이 실제로 닿는 이 시점에 실행.
	// 이 람다는 TransferItem이 분기별로 세팅하며, 그 자체가 사용자가 요구한 "들고 있으면 소켓에서 떼고,
	// 안 들고 있으면 소켓에 붙인다"를 구현한다 — 다만 판단을 여기(Notify 시점)가 아니라 TransferItem
	// 시점에 내린다. 여기서 HeldItem만 보고 즉석 판단하면 안 되는 이유가 둘 있다:
	//   ① 엔진이 역재생 중에도 이 Notify를 다시 발동시켜(아래 ③ 주석 참고) 방금 붙인 상자를 곧바로
	//      다시 떼어버린다.
	//   ② 어떤 아이템을 붙일지 / 뗀 뒤 어디로 스냅할지(선반 슬롯 마커, 트레이 종점) / 배송로봇 쪽
	//      페이로드를 같이 붙이고 뗄지 같은 문맥이 Notify 시점엔 없다.
	// 한 번 실행하면 즉시 비워, 재발동해도 두 번 실행되지 않게 한다.
	if (PendingGrabContactAction)
	{
		PendingGrabContactAction();
		PendingGrabContactAction = nullptr;
	}
	else
	{
		// 되감으며 이 Notify를 다시 지나갈 때 정상적으로 도달하는 경로라 Warning은 과하다(위 ① 참고).
		UE_LOG(LogFactoryDispatch, Verbose, TEXT("[%s] GrabContact 재발동 — 보류된 부착/해제가 이미 처리됨(역재생 중 재진입으로 정상)"), *DisplayName);
	}

	// 버그 수정(사용자 지시) — 이번 그랩이 배송로봇과의 핸드오프였을 때만, 손이 실제로 닿는 이 시점에
	// "동작 완료" 신호를 보낸다(선반/트레이 그랩이면 PendingHandoffNotifyRobot이 비어있어 아무 일도 안 함).
	// 위 PendingGrabContactAction 실행 후에 호출해야, 배송로봇 쪽 PayloadItem 부착/해제가 먼저 반영된
	// 상태에서 NotifyAtlasHandoffMotionComplete의 "PayloadItem 유무로 방향 판단" 로직이 정확히 동작한다.
	if (AFactoryTransportRobot* Robot = PendingHandoffNotifyRobot.Get())
	{
		Robot->NotifyAtlasHandoffMotionComplete();
	}
	PendingHandoffNotifyRobot = nullptr;

	// ③ 사용자 지시(2026-08-04) — 여기가 애니메이션의 접촉 지점이자 **재생 방향 전환점**이다.
	// 지금까지 화면상으로는 "물품을 향해 팔을 내미는" 동작이었고(PlayGrabMontage가 접촉 포즈의 반대편
	// 끝에서 출발시킨다), 여기서 방향을 뒤집으면 "잡고 당겨오는" 동작이 이어진다.
	// 부착 시점과 방향 전환 시점이 원래 같은 순간이라 Notify 하나로 충분하다 — 한때 둘로 나눴다가
	// "GrabReverse는 반드시 GrabContact 뒤"라는 애셋 쪽 배치 제약이 생겨 사고가 났고, 다시 합쳤다.
	//
	// [참고 — 방향 전환 지점에서 Idle이 비치던 문제] 엔진의 자동 블렌드 아웃은 몽타주 끝에서가 아니라
	// "끝나기 BlendOut 시간만큼 전"에 시작된다(AnimMontage.cpp의 `PlayTimeToEnd <= BlendOutTriggerTime`
	// 판정 — 역방향 재생 중에는 "끝"이 프레임 0 쪽이다). Notify를 그 경계 근처에 두면 이미 페이드가
	// 진행 중이라 방향을 뒤집어도 가중치가 계속 떨어져 그 틈으로 Idle State가 비친다. 해결은 코드가 아니라
	// 몽타주 애셋의 `Blend Out Trigger Time`을 0으로 두는 것(사용자 확인 완료).
	UAnimInstance* AnimInstance = GetMesh() ? GetMesh()->GetAnimInstance() : nullptr;
	UAnimMontage* ActiveMontage = AnimInstance ? AnimInstance->GetCurrentActiveMontage() : nullptr;
	if (!ActiveMontage)
	{
		// 몽타주 미배정 시의 즉시 폴백 경로(PlayGrabMontage 참고) — 전환할 대상 자체가 없다. 정상.
		return;
	}

	// 목표 방향은 언제나 "출발 방향의 반대"다 — 접촉 포즈가 프레임 0인 애셋(트레이)은 역재생으로
	// 출발했으니 정방향으로, 나머지는 정재생으로 출발했으니 역방향으로 뒤집는다.
	const float PlayRate = FMath::Max(GrabMontagePlayRate, KINDA_SMALL_NUMBER);
	const float TargetPlayRate = IsContactPoseFirstGrabMontage(ActiveMontage) ? PlayRate : -PlayRate;

	// 엔진은 역방향 재생 중에도 Notify를 다시 발동시키고(AnimMontage.cpp의 FindFirstBranchingPointMarker
	// bSearchBackwards 경로), 방향을 뒤집은 직후 이 Notify를 곧바로 다시 지나가기도 한다.
	// 이미 목표 방향이면 아무것도 하지 않아야 정↔역을 무한 왕복하지 않는다.
	if ((AnimInstance->Montage_GetPlayRate(ActiveMontage) > 0.f) == (TargetPlayRate > 0.f))
	{
		return;
	}

	AnimInstance->Montage_SetPlayRate(ActiveMontage, TargetPlayRate);
}

void AFactoryAtlasRobot::AttachHeldItem(ALogisticsItem* Item)
{
	HeldItem = Item;
	if (Item && GetMesh())
	{
		// 버그 수정 — 풀에서 꺼낸 물품은 콜리전이 켜져 있어(TryAcquireItem), 그대로 부착하면 아틀라스
		// 콜리전과 겹쳐 물리 디페네트레이션으로 아틀라스가 멀리 튕겨나가는 문제가 있었다. 들려있는 동안은
		// 아무와도 충돌할 필요가 없으므로 부착 시점에 꺼둔다.
		Item->SetActorEnableCollision(false);

		// 버그 수정 — 아직 스켈레탈 메시 애셋이 없는 상태(아트 미제작)에서 소켓 이름을 그대로 넘기면
		// 매 틱 "No SkeletalMesh for Component" 경고가 반복 출력된다. 소켓이 실제로 있을 때만 지정.
		const FName SocketName = GetMesh()->DoesSocketExist(HeldItemSocketName) ? HeldItemSocketName : NAME_None;
		Item->AttachToComponent(GetMesh(), FAttachmentTransformRules::SnapToTargetNotIncludingScale, SocketName);
	}
}

void AFactoryAtlasRobot::DetachHeldItem()
{
	if (HeldItem)
	{
		HeldItem->DetachFromActor(FDetachmentTransformRules::KeepWorldTransform);
	}
	HeldItem = nullptr;
}

void AFactoryAtlasRobot::GetLifetimeReplicatedProps(TArray<FLifetimeProperty>& OutLifetimeProps) const
{
	Super::GetLifetimeReplicatedProps(OutLifetimeProps);

	DOREPLIFETIME(AFactoryAtlasRobot, HeldItem);
}
