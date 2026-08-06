// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "GameFramework/GameStateBase.h"
#include "Agent/RepairTypes.h"
#include "EventBus/FactoryEventTypes.h"
#include "Assignment/DeliveryOrderSubsystem.h"
#include "SmartFactoryManager.generated.h"

class AFactoryAgentBase;
class AFactoryNPCHuman;

DECLARE_MULTICAST_DELEGATE(FOnVendorOrdersUpdated);

// Docs/03_InventoryOrder.md §3 — 6단계 대상.
UCLASS()
class AMSmartFactoryManager : public AGameStateBase
{
	GENERATED_BODY()

public:
	// Docs 이탈, 승인됨 — UDeliveryOrderSubsystem::ActiveOrders의 리플리케이트 표시 전용 사본.
	// UpdateVendorOrderDisplays가 채우고, 클라이언트에서는 OnRep_VendorOrderDisplays로 UI 갱신을 트리거한다.
	UPROPERTY(ReplicatedUsing = OnRep_VendorOrderDisplays, BlueprintReadOnly)
	TArray<FVendorOrderDisplay> VendorOrderDisplays;

	// UVendorOrderListWidget이 구독 — 서버/클라이언트 양쪽에서 VendorOrderDisplays가 바뀔 때마다 발생.
	FOnVendorOrdersUpdated OnVendorOrdersUpdated;

	// 전역 단일 재주문 쿨다운("차량 연계" 이전까지의 임시 제약, Docs/14_OpenIssues.md 참고).
	// 임시로 5초 — 나중에 이펙트/카운트다운 UI를 붙이기 전까지는 짧게 둬서 테스트 편의를 우선한다.
	UPROPERTY(EditDefaultsOnly, BlueprintReadOnly, Category = "Balance|Economy")
	float ReorderCooldownSeconds = 5.f;

	// 버그 수정(사용자 지시) — 웨이포인트 그래프가 촘촘한 격자라 목적지까지 총 거리가 동일한 경로가
	// 여러 개 존재할 때, 계단식 지그재그 대신 방향 전환이 적은 경로를 선호하도록 UFactoryWaypointNavigation
	// Subsystem::FindPath가 방향 전환마다 가상 비용을 더한다(08_Navigation.md 참고). 격자 간격이 구간마다
	// 다르고(짧은 곳은 100유닛) 완전한 직각도 아니라서(사용자 확인), 고정값 대신 지금 밟는 간선 길이에 대한
	// 비율로 계산 — 간격이 짧은 구간에서 턴 하나 피하자고 여러 칸을 우회하는 과잉 반응을 막는다. Docs에
	// 없는 구현값 — WorldSubsystem에 직접 두면 BP 서브클래스 편집값이 GetSubsystem()에 반영 안 되는
	// 기존 버그(ItemPriceTable 등과 동일 사유)가 있어 GameState인 이 클래스에 둔다.
	UPROPERTY(EditDefaultsOnly, BlueprintReadOnly, Category = "Balance|WaypointNav")
	float WaypointTurnPenaltyRatio = 1.5f;

	// 이 각도(도) 이내의 방향 차이는 직선으로 취급(턴으로 안 침) — 격자가 완전한 직각이 아니라서
	// 약간의 배치 오차/틀어짐까지 매번 턴으로 잡으면 페널티가 과하게 자주 붙는다.
	UPROPERTY(EditDefaultsOnly, BlueprintReadOnly, Category = "Balance|WaypointNav")
	float WaypointStraightAngleToleranceDegrees = 15.f;

	// 버그 수정(사용자 리포트, 2026-08-07) — 예전엔 FindPath가 점유된 노드를 아예 그래프에서 빼버렸다
	// (벽 취급). 그래서 격자 구간에서 마주친 두 로봇이 재탐색해도 "좌우로 90도 꺾어 우회"하는 경로를
	// 찾지 못하고 "경로 없음"으로 실패했고(실측: 양보한 Atlas-08이 무한 재시도에 갇힘), 결국 상대가
	// 비켜주기만 기다리는 동작이 됐다. 점유는 곧 풀리는 일시적 상태이므로 벽이 아니라 비용이어야 한다 —
	// 우회로가 이 페널티보다 싸면 우회하고, 없으면 그 노드를 지나는 경로를 짠 뒤 홉 예약 단계에서
	// 기다린다(그 대기는 이미 순환 감지/타임아웃이 처리한다).
	// 턴 페널티와 같이 그래프 평균 간선 길이의 배수다 — 4.0이면 "우회로가 평균 4칸보다 짧으면 우회".
	UPROPERTY(EditDefaultsOnly, BlueprintReadOnly, Category = "Balance|WaypointNav", meta = (ClampMin = "0.0"))
	float WaypointOccupiedPenaltyRatio = 4.f;

	// 버그 수정(사용자 리포트, 2026-08-07) — 위 페널티 하나로는 차선 변경이 절대 일어나지 않았다.
	// 4차선 통로에 빈 차선이 있는데도 로봇들이 막힌 로봇을 밀며 기다렸는데, 플래너 입장에선 그게 옳은
	// 계산이었다: 차선을 바꿔 돌아오려면 턴이 4회 필요하고 턴 1회 비용이 평균 간선 길이의 1.5배라
	// 왕복 턴만 6배, 추가 거리까지 8배가 넘는다 — 점유 페널티 4배보다 비싸다.
	// 그래서 "곧 비켜날 로봇"과 "정체된 로봇"을 나눈다. 점유자가 AFactoryAgentBase::IsStalledOnGraph()
	// (다음 홉 예약 대기 / Waitbound 대기 / Pause / 고장)이면 이 비율을 대신 쓴다. 기본 12는 차선 변경
	// 왕복 비용(약 8배)을 확실히 넘겨 우회가 선택되도록 잡은 값 — 실기 조정 대상이다.
	UPROPERTY(EditDefaultsOnly, BlueprintReadOnly, Category = "Balance|WaypointNav", meta = (ClampMin = "0.0"))
	float WaypointStalledOccupiedPenaltyRatio = 12.f;

	// 외부업체 랜덤 주문. 배열 크기가 곧 업체 수(요구사항은 5, 나중에 조정 가능).
	UPROPERTY(EditDefaultsOnly, BlueprintReadOnly, Category = "Balance|Economy")
	TArray<FName> VendorNames = { TEXT("Vendor A"), TEXT("Vendor B"), TEXT("Vendor C"), TEXT("Vendor D"), TEXT("Vendor E") };

	// 업체마다 다음 주문까지 대기하는 랜덤 간격의 최소/최대(초).
	UPROPERTY(EditDefaultsOnly, BlueprintReadOnly, Category = "Balance|Economy")
	float MinOrderIntervalSeconds = 30.f;

	UPROPERTY(EditDefaultsOnly, BlueprintReadOnly, Category = "Balance|Economy")
	float MaxOrderIntervalSeconds = 90.f;

	// 한 번 생성될 때 품목(A/B/C)당 랜덤 수량 범위. 0 포함 — 이번 라운드에 그 품목은 요청 안 함을 표현.
	UPROPERTY(EditDefaultsOnly, BlueprintReadOnly, Category = "Balance|Economy")
	int32 MinQuantityPerItem = 0;

	UPROPERTY(EditDefaultsOnly, BlueprintReadOnly, Category = "Balance|Economy")
	int32 MaxQuantityPerItem = 10;

	// UDeliveryOrderSubsystem이 ActiveOrders 변경 시마다 호출(주문 생성/수락 등).
	void UpdateVendorOrderDisplays(const TArray<FDeliveryOrder>& ActiveOrders);

	// 5단계 신규 — 이번 세션에서 EItemType별로 몇 번 메시 컴포넌트(0=MeshItemA/1=B/2=C)를 쓸지의 매핑.
	// 서버가 BeginPlay에서 한 번만 셔플해서 정하고, 판이 끝날 때까지 유지된다(ALogisticsItem::UpdateItemMesh가 참조).
	UPROPERTY(Replicated, BlueprintReadOnly)
	TArray<uint8> ItemTypeToMeshSlot;

	// 사용자 지시 — 로그/아웃라이너 이름 통일(AFactoryAgentBase::DisplayName)용 타입별 일련번호 발급.
	// 정적/전역 카운터 대신 여기 두는 이유 — 서버 권위 인스턴스가 확실히 하나뿐인 자리에 둬야 같은
	// 프로세스에서 도는 여러 PIE 인스턴스끼리 카운터가 새지 않는다.
	int32 AllocateNextAgentDisplayNumber(EActorType ActorType);

	void RequestMaintenance(AFactoryAgentBase* Agent, ERepairType RepairType);
	void OnAgentBecameIdle(AFactoryAgentBase* Agent);
	void OnRepairCompleted(AFactoryAgentBase* Agent);
	AFactoryNPCHuman* FindNearestAvailableNPC(const FVector& Location) const;

	// Docs에 없는 구현값 — 정비 사이클(NPC 접근+수리) 단독 테스트용. 레벨의 Idle 상태 Atlas/TransportRobot
	// 중 아무거나 하나를 골라 실제 고장 처리(TriggerBreakdown)를 강제 호출한다. Level BP에서 키 바인딩으로 호출.
	UFUNCTION(BlueprintCallable, Category = "Debug")
	void DebugForceRandomBreakdown();

	// 버그 수정 — RequestMaintenance 호출 시점에 가용 NPC가 없으면 PendingMaintenanceQueue에 쌓아두고
	// 조용히 리턴한다(재시도가 없어 배정자 없이 영구히 Broken으로 방치되던 문제). URepairProgressComponent::
	// OnRepairCompleted가 NPC를 사무실로 돌려보내기 전에 이 함수로 먼저 대기열을 확인한다.
	// 큐에서 아직 유효한(여전히 Broken이고 정비자가 없는) 항목을 찾으면 NPC를 배정하고 true를 반환한다.
	bool TryAssignNextPendingMaintenance(AFactoryNPCHuman* NPC);

	virtual void GetLifetimeReplicatedProps(TArray<FLifetimeProperty>& OutLifetimeProps) const override;

protected:
	virtual void BeginPlay() override;

	UFUNCTION()
	void OnRep_VendorOrderDisplays();

private:
	UPROPERTY()
	TArray<TWeakObjectPtr<AFactoryAgentBase>> PendingMaintenanceQueue;

	// AllocateNextAgentDisplayNumber 전용 부기 값(서버 전용, 리플리케이트 불필요 — 매겨진 결과값인
	// AFactoryAgentBase::DisplayName만 리플리케이트되면 충분하다).
	TMap<EActorType, int32> AgentDisplayNameCounters;
};
