// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "Agent/FactoryAgentBase.h"
#include "Agent/DispatchTypes.h"
#include "FactoryTransportRobot.generated.h"

class ALogisticsItem;
class URepairProgressComponent;
class UStaticMeshComponent;
class AHorizontalTray;

// Docs/04_Agent_AI.md §4 — 5단계 대상.
// UOutboundDispatchSubsystem 호출부(07_TaskAssignment.md, 6단계)는 아직 없어 해당 지점만 주석 처리.
UCLASS()
class AFactoryTransportRobot : public AFactoryAgentBase
{
	GENERATED_BODY()

public:
	AFactoryTransportRobot();

	// 디버깅 편의 — VisibleAnywhere 없이는 디테일 패널에 안 뜬다.
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly)
	FTransportTask CurrentTask;

	UPROPERTY(VisibleAnywhere, Replicated, BlueprintReadOnly)
	TObjectPtr<ALogisticsItem> PayloadItem;

	UPROPERTY(BlueprintReadOnly)
	int32 OperationCount = 0;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|Maintenance")
	int32 MaintenanceThreshold = 20;

	// Docs에 없는 구현값 — OnTaskCompleted 1회당 OperationCount 증가량(원래 매직넘버 1로 하드코딩돼 있었음).
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|Maintenance")
	int32 OperationCountPerTask = 20;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|Breakdown")
	float BreakdownChanceBase = 0.05f;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|Breakdown")
	float BreakdownChanceOverageMultiplier = 0.02f;

	// 버그 수정 — 플레이테스트로 조정될 값인데 static constexpr로 하드코딩돼 있어 재컴파일 없이 못 바꿨다.
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|Breakdown")
	float MaxBreakdownChanceCap = 0.40f;

	// 버그 수정 — ComputeCurrentBreakdownChance의 매직넘버(5)를 노출.
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|Breakdown")
	int32 OverageOperationsPerStep = 5;

	UPROPERTY()
	TObjectPtr<URepairProgressComponent> RepairComponent;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Item")
	FName PayloadItemSocketName = TEXT("ItemSocket");

	// 버그 수정 — 트레이의 배송로봇 작업 지점은 좌표 하나뿐이라(선반 슬롯과 달리 예약이 없었음) 물량이
	// 몰리면 두 번째 로봇이 첫 번째가 서있는 지점으로 이동을 시도해 영구 차단될 수 있었다. 점유 중이면
	// 이 간격으로 재시도한다.
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|WorkZone")
	float TrayZoneRetryIntervalSeconds = 1.f;

	// 버그 수정(사용자 지시) — 무한궤도처럼 제자리 회전 후 이동. 이 각도(도) 이상 방향이 바뀔 때만
	// 회전 단계를 거치고, 그 이하는 기존처럼 즉시 이동(사소한 보정까지 매번 멈춰 도는 건 부자연스럽다).
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|Movement")
	float TurnInPlaceAngleThreshold = 15.f;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|Movement")
	float TurnInPlaceAngularSpeed = 180.f;

	virtual bool IsMaintenanceDue() const override;
	virtual float GetOperationRatio() const override;
	virtual int32 GetOperationCount() const override { return OperationCount; }
	virtual void ApplyRestDecay(int32 Amount) override;
	virtual bool TryGetCarriedItemType(EItemType& OutItemType) const override;
	virtual FGuid GetCurrentAssignmentID() const override { return CurrentTask.TaskID; }
	virtual void ResumeAfterRepair() override;
	virtual URepairProgressComponent* GetRepairComponent() const override { return RepairComponent; }
	virtual void DebugForceBreakdown() override { TriggerBreakdown(); }
	virtual void OnArrivedAtDestination() override;
	virtual void OnMoveFailedPermanently() override;
	// 안전거리/FinalHop 트레이스가 이번 트립의 짝(아틀라스)을 장애물로 오인해 접근을 멈추지 않도록 제외.
	virtual AFactoryAgentBase* GetCurrentTripPartner() const override;
	// 버그 수정(사용자 지시, Waitbound) — 선반 마커는 깊이축으로만 떨어져 있어(Lateral 오프셋 없음)
	// 배송로봇 마커가 아틀라스 마커보다 항상 선반에서 더 멀다 — 배송로봇이 먼저 도착해 정지하면 뒤따르는
	// 아틀라스가 물리적으로 가로막힌다. Waitbound에서 짝 아틀라스가 먼저 도착(Working)했는지 확인한 뒤에만
	// 마커로 진입한다.
	virtual bool CanProceedFromWaitbound() const override;
	// 버그 수정(사용자 지시) — 이 로봇만 제자리 회전 후 이동(TurnInPlaceAngleThreshold/AngularSpeed 사용).
	virtual bool ShouldTurnInPlaceBeforeMoving() const override { return true; }
	// 트립 ID 조회가 빗나가는 구간을 목적지 작업존 점유자로 메운다(구현부 주석 참고).
	virtual AFactoryAgentBase* GetTraceExemptAgent() const override;

	virtual float GetTurnInPlaceAngleThresholdDegrees() const override { return TurnInPlaceAngleThreshold; }
	virtual float GetTurnInPlaceAngularSpeedDegrees() const override { return TurnInPlaceAngularSpeed; }
	// 짝 아틀라스가 정비 중인 NPC 때문에 다른 선반칸으로 재할당됐을 때 같이 갱신한다(같은 트립이니
	// 물리적으로 같은 칸에서 만나야 핸드오프가 성립한다). 이미 그 칸으로 이동/도착해 있었다면 새 칸으로
	// 다시 이동시킨다.
	void RetargetCurrentTaskSlot(int32 NewFloorIndex, int32 NewSlotIndex);
	void AcceptTransportTask(const FTransportTask& Task);
	void EvaluateRotationOrContinue();
	void OnTaskCompleted();

	// 6단계 신규 — 배송로봇은 트레이/선반을 직접 건드리지 않고, 아틀라스가 소켓으로 직접 주고받는다.
	// 아틀라스가 TransferItem(Destination=this)로 물품을 건널 때 호출 — 이벤트 발행 등 장부 처리만
	// 하고 끝(시각적 부착은 더 이상 여기서 안 함 — 사용자 지시(2026-07-26), 아래 AttachPayloadVisualOnly
	// 참고. 출발도 더 이상 여기서 안 함 — 버그 수정(사용자 지시), NotifyAtlasHandoffMotionComplete가 이어받는다).
	void OnItemGivenByAtlas();
	// 아틀라스가 TransferItem(Source=this)로 물품을 가져갈 때 호출 — 대기존 반납 등 장부 처리만 하고
	// 끝(시각적 분리는 더 이상 여기서 안 함 — 사용자 지시(2026-07-26), 아래 DetachPayloadVisualOnly 참고.
	// 트립 완료 처리도 더 이상 여기서 안 함 — 버그 수정(사용자 지시), NotifyAtlasHandoffMotionComplete가 이어받는다).
	void OnItemCollectedByAtlas();

	// 사용자 지시(2026-07-26) — OnItemGivenByAtlas/OnItemCollectedByAtlas에서 시각적 부착/해제만
	// 분리. 아틀라스가 자신의 GrabContact 처리(HandleGrabContactReached)와 같은 시점에 직접 호출해,
	// 핸드오프 양쪽(아틀라스 손 / 로봇 소켓)이 같은 순간에 아이템이 옮겨가 보이도록 한다.
	void AttachPayloadVisualOnly(ALogisticsItem* Item);
	void DetachPayloadVisualOnly();

	// 버그 수정(사용자 지시) — 아틀라스의 그랩 몽타주 Notify(손이 실제로 소켓에 닿는 시점)가 호출.
	// 지붕을 닫고, PayloadItem이 채워져 있으면(방금 받음) DropoffPoint로 출발, 비어있으면(방금 내줌)
	// 트립 완료 처리를 진행한다 — 지붕이 닫히기 전에 팔과 충돌하며 움직이는 것을 막기 위해 이 시점까지
	// 미뤄뒀다.
	void NotifyAtlasHandoffMotionComplete();

	// 실제 소켓("ItemSocket", BodyMeshComponent 기준) 월드 위치 — 아틀라스가 IK 손 타겟으로 사용.
	FVector GetItemSocketWorldLocation() const;

	// 사용자 지시(2026-08-05) — 배송로봇은 아틀라스와 동일하게 작업 마커를 바라보되, 적재부가 마커를
	// 향해야 하므로 Z축(Yaw)으로 이만큼 더 돈다. 메쉬의 정면이 어느 쪽인지에 따라 부호를 뒤집어야 할 수
	// 있어 에디터에서 조정 가능하게 노출.
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|WorkPosition")
	float WorkFacingYawOffsetDegrees = 90.f;

	// 작업마커 도착 시 자동 개방(아틀라스와 신호 주고받지 않음 — OnArrivedAtDestination이 호출).
	UFUNCTION(BlueprintImplementableEvent, Category = "Roof")
	void BP_OnRoofOpenRequested();

	// NotifyAtlasHandoffMotionComplete가 호출.
	UFUNCTION(BlueprintImplementableEvent, Category = "Roof")
	void BP_OnRoofCloseRequested();

	virtual void GetLifetimeReplicatedProps(TArray<FLifetimeProperty>& OutLifetimeProps) const override;

protected:
	virtual void BeginPlay() override;

private:
	float ComputeCurrentBreakdownChance() const;
	// EvaluateRotationOrContinue의 확률 롤 성공 시 / DebugForceBreakdown 강제 호출 시 공용으로 쓰는 실제 고장 처리.
	void TriggerBreakdown();

	// 7단계 후속 — EvaluateRotationOrContinue가 자리를 비우기 전 확인하는 "교대 가능한 로봇이 있는가" 체크.
	bool HasRestedTransportRobotAvailable() const;

	// PickupPoint/DropoffPoint가 Tray면 GetTransportRobotWorkLocation(), Shelf면 방향에 맞는
	// 스테이징 트랜스폼 위치를 반환한다(선반은 슬롯 개념이 없는 로봇 대기 지점 1곳뿐).
	FVector GetTaskPointLocation(AActor* PointActor, bool bIsPickupSide) const;

	// 사용자 지시(2026-08-05) — 작업 마커 자체의 월드 위치(Tray는 ItemEndMarker, Shelf는 슬롯 마커).
	// 예전엔 마커에 저장된 회전값을 그대로 썼으나, 이제 아틀라스와 동일하게 "마커를 바라보는" 각도를
	// 위치에서 계산한다(WorkFacingYawOffsetDegrees만큼 추가 회전).
	FVector GetTaskPointMarkerLocation(AActor* PointActor) const;

	// 버그 수정 — PointActor가 Tray면 이동 전에 TransportRobotWorkZone을 먼저 예약한다. 이미 다른
	// 배송로봇이 점유 중이면 이동을 미루고 TrayZoneRetryIntervalSeconds마다 재시도한다(선반은 슬롯
	// 단위로 이미 예약되므로 대상이 아님). AcceptTransportTask/OnItemGivenByAtlas가 공용으로 호출.
	void TryStartMoveToPoint(AActor* PointActor, bool bIsPickupSide);

	// 버그 수정 — 같은 트립을 담당하는 아틀라스를 찾아 Crowd 상호 회피를 미리 꺼둔다(핸드오프 지점에서
	// 서로를 피하려다 밀고 당기며 이동 실패하는 문제, FactoryAtlasRobot의 대응 함수와 짝). 해제는
	// 아틀라스 쪽에서 TransferItem 성공 시 처리한다(SetAvoidanceIgnoreActor가 양쪽을 동시에 되돌림).
	class AFactoryAtlasRobot* FindAtlasForTrip(const FGuid& TripTaskID) const;
	void RetryMoveToPendingPoint();
	// 현재 점유 중인 트레이 예약이 있으면 반납. 다음 목적지로 넘어갈 때(TryStartMoveToPoint 진입 시)와
	// 트립이 완전히 끝날 때(OnItemCollectedByAtlas) 둘 다 호출해 항상 반납되도록 한다.
	void ReleaseReservedTrayZone();

	// 버그 수정 — 배송로봇은 스켈레탈 메시가 없는(ACharacter::GetMesh()가 항상 빈) 모델이라, 물품 소켓
	// ("ItemSocket")은 실제로 BP에 추가된 스태틱 메시 컴포넌트 쪽에 있다. BeginPlay에서 그 컴포넌트를
	// 찾아 캐싱해두고 OnItemGivenByAtlas가 GetMesh() 대신 이걸 부착 대상으로 쓴다.
	UPROPERTY()
	TObjectPtr<UStaticMeshComponent> BodyMeshComponent;

	// TryStartMoveToPoint가 예약에 실패했을 때 기억해두는 재시도 대상.
	TWeakObjectPtr<AActor> PendingMovePoint;
	bool bPendingMoveIsPickupSide = false;
	FTimerHandle TrayZoneWaitTimerHandle;

	// 지금 점유 중인 트레이 배송로봇 작업 지점(없으면 무효) — ReleaseReservedTrayZone이 참조.
	TWeakObjectPtr<AHorizontalTray> ReservedTrayZone;
};
