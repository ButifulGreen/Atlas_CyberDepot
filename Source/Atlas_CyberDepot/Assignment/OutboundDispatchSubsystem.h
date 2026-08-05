// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "Subsystems/WorldSubsystem.h"
#include "Agent/DispatchTypes.h"
#include "Infrastructure/HorizontalTray.h"
#include "OutboundDispatchSubsystem.generated.h"

class AFactoryAtlasRobot;
class AFactoryTransportRobot;
class AFactoryAgentBase;
class AStorageShelf;
class AIdleWaitingZone;
struct FDeliveryOrder;

// Docs/07_TaskAssignment.md §7 — 6단계 대상. 06_Infrastructure.md, 04_Agent_AI.md가 먼저 준비돼 있어야 한다.
UCLASS()
class UOutboundDispatchSubsystem : public UWorldSubsystem
{
	GENERATED_BODY()

public:
	UPROPERTY(BlueprintReadOnly)
	TArray<FStationAssignment> ActiveStationAssignments;

	UPROPERTY(BlueprintReadOnly)
	TArray<FTransportTask> PendingTransportTasks;

	void DecomposeOrder(const FDeliveryOrder& Order);
	// 8단계 — 해당 주문에서 파생된 작업이 전부 미배정 상태일 때만 제거하고 true 반환, 하나라도 배정됐으면 false
	bool TryCancelAssignmentsForOrder(const FGuid& OrderID);
	bool TryAssignIdleAtlas(AFactoryAtlasRobot* Atlas, FStationAssignment& OutAssignment);
	bool TryAssignIdleTransportRobot(AFactoryTransportRobot* Robot, FTransportTask& OutTask);
	void HandoffStationAssignment(const FGuid& AssignmentID, AFactoryAtlasRobot* From, AFactoryAtlasRobot* To);
	void OnStationAssignmentCompleted(const FGuid& AssignmentID);
	// 버그 수정(사용자 지시, 2026-07-24) — 외부업체 주문(FDeliveryOrder)에서 파생된 작업이 몇 개나
	// 남았는지 세어, 전부 끝나면 UDeliveryOrderSubsystem::MarkOrderCompleted로 알린다. 이게 없으면
	// 업체 타이머(GenerateRandomVendorOrder)가 "이미 로봇이 배송 중인 Accepted 주문"인지 구분할 방법이
	// 없어, 배송 완료 전에 새 랜덤 주문으로 조용히 덮어써질 수 있었다.
	void DecrementOrderWorkCount(const FGuid& OrderID);

	// 버그 수정(사용자 지시, 근본 원인인 회피 국소최소 문제와 별개로 우선 반영) — OnMoveFailedPermanently는
	// 재큐잉하지 않는 게 원래 의도였지만, 회피가 막힌 지점에서 배정이 조용히 죽어 사이클 전체가 멈추는
	// 빈도가 테스트를 막을 정도로 잦아졌다. 실패한 배정을 새 AssignmentID로 다시 큐에 넣어 다른 아틀라스가
	// 이어받게 한다 — 같은 지점이 계속 막히면 다음 아틀라스도 반복해서 실패할 수 있다는 트레이드오프는 감수.
	void RequeueStationAssignment(FStationAssignment Assignment);
	// TaskID는 유지 — 이 값으로 아틀라스 쪽 ReservedSlots(TripTaskID)와 짝지어지므로 바뀌면 영구 미아가 된다.
	void RequeueTransportTask(const FTransportTask& Task);

	// 문서는 TaskID만 받지만, 이벤트에 실을 ActorID/ActorType을 얻으려면 호출자(로봇)가 필요해 매개변수로 추가
	void OnTransportTaskCompleted(const FGuid& TaskID, AFactoryTransportRobot* Robot);

	// 6단계 신규 — 월드의 Idle 상태 아틀라스/배송로봇에게 대기 중인 배정/작업을 밀어넣는다(Push).
	// DecomposeOrder/EnqueueInboundWork가 새 작업을 만든 직후 호출.
	void TryDispatchIdleAgents();

	// 6단계 신규 — InventoryOrderSubsystem::TryPlaceOrder가 Inbound 트레이에 물품을 올린 직후 호출.
	// TrayWorkZone(Tray) + ShelfInboundZone(Shelf) 배정과 이를 잇는 FTransportTask를 생성한다.
	void EnqueueInboundWork(EItemType ItemType, AHorizontalTray* Tray, AStorageShelf* Shelf);

	// 재사용을 위해 public으로 노출 — InventoryOrderSubsystem이 동일한 조회 로직을 다시 구현하지 않고 가져다 쓴다.
	AStorageShelf* FindShelfForItemType(EItemType ItemType) const;
	AHorizontalTray* FindTrayForItemType(EItemType ItemType, ETrayDirection Direction) const;

	// 성능 수정(v1.0.0 정리) — 예전엔 로봇을 찾을 때마다 UGameplayStatics::GetAllActorsOfClass로 월드 전체
	// 액터를 순회하고 TArray를 새로 할당했다. 그런데 그 호출들이 전부 초 단위 반복 경로에 있었다:
	// GetCurrentTripPartner()는 안전 트레이스 2종이 에이전트마다 1초마다, CanProceedFromWaitbound()는
	// Waitbound 재확인이 1초마다, FindWaitingTransportRobot()은 OnWorkingTick이 1초마다 부른다.
	// AFactoryAgentBase가 BeginPlay/EndPlay에서 스스로 등록/해제하는 이 목록을 대신 순회하면 월드 스캔도
	// 힙 할당도 없다(로봇 수는 수십 대 규모라 선형 탐색으로 충분).
	void RegisterAgent(AFactoryAgentBase* Agent);
	void UnregisterAgent(AFactoryAgentBase* Agent);
	const TArray<TWeakObjectPtr<AFactoryAtlasRobot>>& GetAtlasRobots() const { return RegisteredAtlasRobots; }
	const TArray<TWeakObjectPtr<AFactoryTransportRobot>>& GetTransportRobots() const { return RegisteredTransportRobots; }
	const TArray<TWeakObjectPtr<AFactoryAgentBase>>& GetAllAgents() const { return RegisteredAgents; }

protected:
	virtual void OnWorldBeginPlay(UWorld& InWorld) override;

private:
	// 7단계 후속 — "선입선출 없이 실행 시 1회만 고정 배정" 규칙. 버그 수정(사용자 지시) — 예전엔
	// AllowedAgentType(단일값)별로 로봇/대기실 풀을 완전히 분리해 이름순으로 그냥 앞에서부터 채웠다
	// (물리적 위치 무관). AllowedAgentTypes가 비트마스크로 바뀌어 한 대기실이 아틀라스/배송로봇을 동시에
	// 받을 수 있게 된 이상 타입별 분리 자체가 부적절해졌고, 이 참에 배정 기준도 "시작 시점에 마커와
	// 물리적으로 가장 가까운 로봇"으로 바꿨다 — 모든 로봇 + 모든 대기실의 모든 슬롯을 한 번에 모아,
	// 아직 안 정해진 슬롯-로봇 쌍 중 가장 가까운 조합을 하나씩 그리디하게 확정한다.
	void AssignHomeIdleZoneSlots();

	// 버그 수정 — UWorldSubsystem::OnWorldBeginPlay는 UWorld::BeginPlay() 안에서 GameMode->StartPlay()보다
	// 먼저 호출된다(엔진 World.cpp). 즉 이 시점엔 레벨의 어떤 액터도 아직 자신의 BeginPlay를 실행하지 않은
	// 상태라, AIdleWaitingZone::ParkingMarkers(자기 BeginPlay에서 캐싱)가 항상 비어있어 AssignHomeIdleZoneSlots가
	// 아무도 배정하지 못하고 조용히 실패했다. 다음 틱으로 미뤄 모든 액터의 BeginPlay가 끝난 뒤 실행한다.
	void RunDeferredWorldBeginPlaySetup();
	// 버그 수정 — 같은 품목을 요청하는 두 주문이 같은 선반/트레이에 대해 각자 별도의 FStationAssignment를
	// 만들어내는 경우, 두 유휴 아틀라스가 동시에 배정받으면 나중에 배정된 쪽은 StartCurrentAssignment의
	// TryReserve*Zone이 실패해 CurrentState==Idle인 채로 배정만 영구히 남는 문제가 있었다.
	// 배정 자체를 병합하는 대신, 배정 시점에 물리적 존이 이미 점유돼 있으면 그 배정을 건너뛰어
	// (여전히 미배정 상태로 큐에 남겨) 다른 로봇이 나중에 자연스럽게 집어가게 한다.
	bool IsZoneOccupied(EWorkZoneType ZoneType, AActor* TargetZoneOwner) const;

	// DecomposeOrder가 생성 시점에 채우고, OnStationAssignmentCompleted/OnTransportTaskCompleted가
	// 실제 완료마다 하나씩 줄인다(재큐잉은 새로 세지 않음 — 같은 작업의 재시도일 뿐이므로). 인바운드
	// 작업(EnqueueInboundWork)은 SourceOrderID가 항상 Invalid라 이 맵에 아예 들어오지 않는다.
	TMap<FGuid, int32> OutstandingWorkCountByOrderID;

	// RegisterAgent/UnregisterAgent가 관리(위 주석 참고). 파괴된 액터를 조용히 걸러내도록 약참조로 담는다.
	TArray<TWeakObjectPtr<AFactoryAgentBase>> RegisteredAgents;
	TArray<TWeakObjectPtr<AFactoryAtlasRobot>> RegisteredAtlasRobots;
	TArray<TWeakObjectPtr<AFactoryTransportRobot>> RegisteredTransportRobots;
};
