// Copyright Epic Games, Inc. All Rights Reserved.

#include "Repair/RepairProgressComponent.h"
#include "Atlas_CyberDepot.h"
#include "Agent/FactoryAgentBase.h"
#include "Agent/FactoryNPCHuman.h"
#include "Agent/FactoryAIController.h"
#include "Assignment/SmartFactoryManager.h"
#include "EventBus/FactoryEventBusSubsystem.h"
#include "Net/UnrealNetwork.h"

URepairProgressComponent::URepairProgressComponent()
{
	PrimaryComponentTick.bCanEverTick = true;
	// 성능 수정(v1.0.0 정리) — 예전엔 모든 아틀라스/배송로봇에 붙은 이 컴포넌트가 세션 내내 매 프레임
	// 틱하면서, 정작 대부분의 시간은 "정비자 0명"으로 곧장 return만 했다. 실제로 정비가 진행되는 동안에만
	// 틱하도록 JoinRepair에서 켜고 OnRepairCompleted/LeaveRepair에서 끈다.
	PrimaryComponentTick.bStartWithTickEnabled = false;
	SetIsReplicatedByDefault(true);
}

void URepairProgressComponent::UpdateTickEnabledForRepairers()
{
	SetComponentTickEnabled(GetValidRepairerCount() > 0);
}

void URepairProgressComponent::TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction)
{
	Super::TickComponent(DeltaTime, TickType, ThisTickFunction);
	TickRepairProgress(DeltaTime);
}

void URepairProgressComponent::JoinRepair(AFactoryAgentBase* Repairer)
{
	if (!Repairer)
	{
		return;
	}

	for (const TWeakObjectPtr<AFactoryAgentBase>& Existing : ActiveRepairers)
	{
		if (Existing.Get() == Repairer)
		{
			return;
		}
	}

	ActiveRepairers.Add(Repairer);
	UpdateTickEnabledForRepairers();
	const AFactoryAgentBase* OwnerAgent = Cast<AFactoryAgentBase>(GetOwner());
	UE_LOG(LogFactoryDispatch, Log, TEXT("[Repair] %s가 %s 정비에 합류 — 진행 시작(참여 인원 %d명)"),
		*Repairer->DisplayName, OwnerAgent ? *OwnerAgent->DisplayName : TEXT("?"), GetValidRepairerCount());
}

void URepairProgressComponent::LeaveRepair(AFactoryAgentBase* Repairer)
{
	if (!Repairer)
	{
		return;
	}

	ActiveRepairers.RemoveAll([Repairer](const TWeakObjectPtr<AFactoryAgentBase>& Entry)
	{
		return Entry.Get() == Repairer;
	});

	UpdateTickEnabledForRepairers();
	const AFactoryAgentBase* OwnerAgent = Cast<AFactoryAgentBase>(GetOwner());
	UE_LOG(LogFactoryDispatch, Log, TEXT("[Repair] %s가 %s 정비에서 이탈(잔여 참여 인원 %d명)"),
		*Repairer->DisplayName, OwnerAgent ? *OwnerAgent->DisplayName : TEXT("?"), GetValidRepairerCount());
}

int32 URepairProgressComponent::GetValidRepairerCount() const
{
	int32 Count = 0;
	for (const TWeakObjectPtr<AFactoryAgentBase>& Repairer : ActiveRepairers)
	{
		if (Repairer.IsValid())
		{
			++Count;
		}
	}

	return Count;
}

float URepairProgressComponent::GetTargetDurationSeconds() const
{
	return CurrentRepairType == ERepairType::FullRepair ? FullRepairDurationSeconds : QuickCheckDurationSeconds;
}

void URepairProgressComponent::TickRepairProgress(float DeltaTime)
{
	AFactoryAgentBase* Owner = Cast<AFactoryAgentBase>(GetOwner());
	if (!Owner || !Owner->HasAuthority())
	{
		return;
	}

	const int32 RepairerCount = GetValidRepairerCount();
	if (RepairerCount <= 0)
	{
		// ActiveRepairers가 0명이 되어도 RepairProgress는 보존되고 진행 속도만 0이 된다.
		return;
	}

	const float TargetDuration = GetTargetDurationSeconds();
	const float PreviousProgress = RepairProgress;
	RepairProgress = FMath::Min(RepairProgress + BaseRepairRate * RepairerCount * DeltaTime, TargetDuration);

	// 매 틱 로그는 스팸이라 25% 문턱값을 넘을 때만 진행 상황을 남긴다 — 진행이 실제로 이뤄지고 있다는 증거용.
	if (TargetDuration > 0.f)
	{
		const int32 PrevStep = FMath::FloorToInt(PreviousProgress / TargetDuration * 4.f);
		const int32 NewStep = FMath::FloorToInt(RepairProgress / TargetDuration * 4.f);
		if (NewStep > PrevStep)
		{
			UE_LOG(LogFactoryDispatch, Log, TEXT("[Repair] %s 수리 진행률 %.0f%% (참여 인원 %d명)"),
				*Owner->DisplayName, RepairProgress / TargetDuration * 100.f, RepairerCount);
		}
	}

	if (RepairProgress >= TargetDuration)
	{
		OnRepairCompleted();
	}
}

void URepairProgressComponent::OnRepairCompleted()
{
	AFactoryAgentBase* Owner = Cast<AFactoryAgentBase>(GetOwner());
	if (!Owner)
	{
		return;
	}

	// OperationCount를 넉넉한 값만큼 감쇠시켜 0으로 리셋 (INT32_MAX를 직접 빼면 부호있는 정수 오버플로 위험이 있어
	// 실제로 도달할 수 없는 값이지만 안전한 큰 상수를 사용). 이건 QuickCheck의 목적 그 자체라 항상 수행한다.
	Owner->ApplyRestDecay(1000000);

	// 버그 수정(사용자 리포트, 2026-08-06) — 예전엔 ResumeAfterRepair를 무조건 불렀다. 하지만 두 정비
	// 유형은 성격이 다르다(AMSmartFactoryManager: 대상이 Broken이면 FullRepair, 아니면 QuickCheck):
	// FullRepair는 고장나 멈춰 선 로봇이 대상이지만, QuickCheck는 정상 가동 중인 로봇이 대상이고 대상의
	// 상태를 전혀 바꾸지 않는다. 즉 QuickCheck에는 되돌릴 상태가 애초에 없다.
	// 그런데도 복귀를 호출하면, NPC가 대기실로 걸어오는 사이 그 로봇이 새 배정을 받아 출발한 경우
	// AFactoryAtlasRobot::ResumeAfterRepair가 CurrentAssignment만 보고 Working으로 덮어써버린다.
	// 그 결과 이동 중인데 CurrentState가 Working이 되어 OnWorkingTick이 그래프 이동 도중에 작업을
	// 시작했다(실측: Atlas-05가 홉 3/14 통과 중 Moving -> Working 전환). 배정을 받은 뒤 NPC가 도착하는
	// 타이밍에만 걸려서 간헐적으로 보였다.
	// 정비 때문에 실제로 멈춰 있던 경우(Broken)만 복귀시킨다.
	if (Owner->CurrentState == EAgentState::Broken)
	{
		Owner->ResumeAfterRepair();

		UE_LOG(LogFactoryDispatch, Log, TEXT("[Repair] %s 정비 완료 — Broken 해제, CurrentState=%s로 복귀"),
			*Owner->DisplayName, *UEnum::GetValueAsString(Owner->CurrentState));
	}
	else
	{
		UE_LOG(LogFactoryDispatch, Log, TEXT("[Repair] %s 정비 완료(QuickCheck) — 멈춘 적이 없어 상태 복귀 생략, CurrentState=%s 유지"),
			*Owner->DisplayName, *UEnum::GetValueAsString(Owner->CurrentState));
	}

	AMSmartFactoryManager* Manager = Owner->GetWorld() ? Owner->GetWorld()->GetGameState<AMSmartFactoryManager>() : nullptr;

	// 정비자를 통보 없이 방치하면 AI NPC는 UnderRepair에 영구히 멈춰 FindNearestAvailableNPC 후보에서
	// 계속 빠진다. Reset 전에 스냅샷을 떠서(재귀적으로 LeaveRepair가 같은 배열을 건드리는 걸 피함)
	// AI 제어 중인 NPC와 빙의 중인 플레이어를 나눠 처리한다(8단계).
	const TArray<TWeakObjectPtr<AFactoryAgentBase>> RepairersSnapshot = ActiveRepairers;

	RepairProgress = 0.f;
	ActiveRepairers.Reset();
	// 정비자 목록이 비었으니 다음 JoinRepair까지 틱을 멈춘다.
	UpdateTickEnabledForRepairers();

	for (const TWeakObjectPtr<AFactoryAgentBase>& RepairerPtr : RepairersSnapshot)
	{
		AFactoryNPCHuman* NPC = Cast<AFactoryNPCHuman>(RepairerPtr.Get());
		if (!NPC)
		{
			continue;
		}

		if (!Cast<AFactoryAIController>(NPC->GetController()))
		{
			// 버그 수정(8단계) — 빙의 중인 플레이어는 AI 재배차 대상이 아니다. 참여 상태만 정리해
			// 다음 상호작용부터 올바르게(재참여) 동작하게 한다.
			NPC->OnJoinedRepairCompleted();
			continue;
		}

		// 버그 수정 — 정비자 없이 대기열에 쌓여있던 다른 Broken 로봇이 있으면 그쪽을 우선 배정하고,
		// 없을 때만 사무실로 복귀시킨다(예전엔 무조건 복귀시켜 대기열이 영원히 안 풀렸다).
		if (Manager && Manager->TryAssignNextPendingMaintenance(NPC))
		{
			continue;
		}

		UE_LOG(LogFactoryDispatch, Log, TEXT("[Repair] %s 정비 종료 — 사무실로 복귀"), *NPC->DisplayName);
		NPC->ReturnToOfficeRoom();
	}

	if (UGameInstance* GI = Owner->GetGameInstance())
	{
		if (UFactoryEventBusSubsystem* EventBus = GI->GetSubsystem<UFactoryEventBusSubsystem>())
		{
			FAnomalyEvent Event;
			Event.Timestamp = FDateTime::UtcNow();
			Event.LogID = FGuid::NewGuid();
			Event.Severity = EEventSeverity::Info;
			Event.ActorID = Owner->AgentID;
			Event.ActorType = Owner->AgentType;
			Event.AnomalyCode = TEXT("Code:006");
			Event.Location = Owner->GetActorLocation();
			EventBus->PublishAnomaly(Event);
		}
	}

	if (Manager)
	{
		Manager->OnRepairCompleted(Owner);
	}
}

void URepairProgressComponent::GetLifetimeReplicatedProps(TArray<FLifetimeProperty>& OutLifetimeProps) const
{
	Super::GetLifetimeReplicatedProps(OutLifetimeProps);

	DOREPLIFETIME(URepairProgressComponent, RepairProgress);
}
