// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "Agent/FactoryAgentBase.h"
#include "Agent/DispatchTypes.h"
#include "TimerManager.h"
#include "FactoryAtlasRobot.generated.h"

class ALogisticsItem;
class URepairProgressComponent;
class AFactoryTransportRobot;
class UAnimMontage;
struct FBranchingPointNotifyPayload;

USTRUCT(BlueprintType)
struct FPendingSlotReservation
{
	GENERATED_BODY()

	// 디버깅 편의 — VisibleAnywhere 없이는 디테일 패널에 안 뜬다.
	UPROPERTY(VisibleAnywhere)
	bool bIsValid = false;

	UPROPERTY(VisibleAnywhere)
	int32 FloorIndex = -1;

	UPROPERTY(VisibleAnywhere)
	int32 SlotIndex = -1;

	// 버그 수정 — 배송로봇 매칭을 거리 추정 대신 이 값(FTransportTask::TaskID와 동일)으로 정확히 짚는다.
	UPROPERTY(VisibleAnywhere)
	FGuid TripTaskID;
};

// Docs/04_Agent_AI.md §4 — 5단계 대상.
// UOutboundDispatchSubsystem 관련 호출부(07_TaskAssignment.md, 6단계)는 아직 없어
// 해당 지점만 주석으로 표시하고 인터페이스/자체 상태 관리만 구현한다.
UCLASS()
class AFactoryAtlasRobot : public AFactoryAgentBase
{
	GENERATED_BODY()

public:
	AFactoryAtlasRobot();

	// 디버깅 편의 — VisibleAnywhere 없이는 디테일 패널에 안 뜬다.
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly)
	FStationAssignment CurrentAssignment;

	UPROPERTY(VisibleAnywhere, Replicated, BlueprintReadOnly)
	TObjectPtr<ALogisticsItem> HeldItem;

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

	// 버그 수정 — ComputeCurrentBreakdownChance의 매직넘버(5)를 노출. OperationCount가
	// MaintenanceThreshold를 이 값만큼 초과할 때마다 BreakdownChanceOverageMultiplier씩 누적된다.
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|Breakdown")
	int32 OverageOperationsPerStep = 5;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly)
	FPendingSlotReservation PendingSlotReservation;

	UPROPERTY()
	TObjectPtr<URepairProgressComponent> RepairComponent;

	// 물품 부착에 쓰이는 스켈레탈 메시 소켓 이름 (아직 아트 에셋이 없어 EditAnywhere로 노출만 해둠)
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Item")
	FName HeldItemSocketName = TEXT("ItemSocket");

	// ABP의 Two-Bone IK가 읽어가는 손 타겟(월드 좌표)과 게이트. TransferItem이 선반 슬롯을 확정하는 시점에 갱신된다.
	UPROPERTY(BlueprintReadOnly, Category = "IK")
	FVector CurrentIKHandTarget = FVector::ZeroVector;

	// 버그 수정(사용자 지시) — 물품을 옮기는 동안 손목이 지면과 수평을 유지해야 기울어지지 않는다.
	// Pitch/Roll은 항상 0, Yaw만 C++에서 계산해 넘긴다(애님BP 쪽 별도 제약 불필요).
	// 버그 수정(사용자 리포트, 2026-08-05) — 예전엔 "집는 순간의 월드 Yaw"를 스냅샷으로 저장했다. 그
	// 결과 몸이 돌아도(예: 트레이를 보다가 배송로봇 쪽으로 회전) 손만 옛 월드 방향에 고정돼 손목이
	// 기형적으로 꺾였다. 이제 매 프레임 액터 Yaw를 따라가므로 "지면과 수평"만 유지하고 방향은 몸을
	// 따라간다. 아틀라스는 작업 전 항상 대상을 바라보도록 회전하므로(PlayGrabMontage) 리치 방향도 일치한다.
	UPROPERTY(BlueprintReadOnly, Category = "IK")
	FRotator CurrentIKHandRotation = FRotator::ZeroRotator;

	// 사용자 지시(2026-08-04) — IK의 실제 존재 이유는 "물품을 든 동안 상자를 지면과 수평으로 유지"하는
	// 것이다(상자 폭에 맞춰 팔을 굽히던 위치 보정은 몽타주를 단일 사이즈로 통합하면서 불필요해졌다).
	// 매 프레임 값이 달라져야 하므로 저장된 프로퍼티가 아니라 조회 함수로 둔다 — ABP의 Event Graph
	// (게임 스레드)에서 읽어 ABP 멤버에 담고, AnimGraph는 그 멤버를 쓴다(IKAlpha와 동일 패턴).
	// 이 함수는 "액터 Yaw + 수평"을 돌려주는 예전 방식이다. 손 회전 계산에는 더 이상 쓰지 않는다
	// (아래 GetCarriedItemRightHandRotation 주석 참고) — 다른 용도로 몸통 기준 수평 회전이 필요할 때만 사용.
	UFUNCTION(BlueprintPure, Category = "IK")
	FRotator GetCarriedItemLevelRotation() const;

	// 사용자 리포트(2026-08-04) — 위 수평 회전만으로는 손바닥 방향이 안 맞는다. 수평은 유지한 채
	// 오른손은 Z축(Yaw) +90°, 왼손은 X축(Roll) 180°가 추가로 필요했다. 손마다 값이 다르고 리깅/
	// 애니메이션에 따라 달라질 값이라 각각 노출한다 — 아래 두 조회 함수가 수평 회전에 이 오프셋을
	// 각 손의 로컬 축 기준으로 얹어서 반환한다.
	// 기본값은 사용자가 실기에서 맞춰본 값(2026-08-04).
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|Grab")
	FRotator CarriedItemRightHandRotationOffset = FRotator(0.f, 0.f, 90.f);

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|Grab")
	FRotator CarriedItemLeftHandRotationOffset = FRotator(0.f, 180.f, 90.f);

	// 버그 수정(사용자 리포트, 2026-08-05) — Yaw의 출처를 액터가 아니라 팔뚝 본으로 바꾼다.
	// 수평 유지에 필요한 건 Pitch/Roll을 0으로 만드는 것뿐인데, 예전엔 Yaw까지 액터 Yaw로 강제해
	// 애니메이션이 만든 팔 방향을 통째로 버렸고 그게 손목 꺾임의 원인이었다. 이제 팔이 향하는 방향은
	// 애니메이션 그대로 두고 기울기만 죽인다.
	// 손뼈(hand_r/hand_l)가 아니라 팔뚝을 기준으로 삼는 이유: 손뼈는 이 값으로 다시 덮어써지므로,
	// 다음 프레임에 자기 출력을 자기 입력으로 읽어 회전이 누적된다(피드백 루프).
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Animation|Grab")
	FName RightHandYawSourceBone = TEXT("lowerarm_r");

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Animation|Grab")
	FName LeftHandYawSourceBone = TEXT("lowerarm_l");

	// ABP의 hand_r / hand_l Transform (Modify) Bone이 각각 읽어간다.
	UFUNCTION(BlueprintPure, Category = "IK")
	FRotator GetCarriedItemRightHandRotation() const;

	UFUNCTION(BlueprintPure, Category = "IK")
	FRotator GetCarriedItemLeftHandRotation() const;

	UPROPERTY(BlueprintReadOnly, Category = "IK")
	bool bIsReachingForItem = false;

	// 버그 수정 — bIsReachingForItem이 TransferItem 한 호출 안에서 true/false로 동기 토글되면
	// 매 프레임 한 번만 값을 읽는 ABP가 true를 절대 관측하지 못한다. 최소 이 시간만큼은
	// true를 유지해 ABP의 FInterpTo가 IK Alpha를 실제로 올릴 시간을 준다. 몽타주가 지정돼 있으면
	// 이 값 대신 몽타주 실제 길이만큼 유지한다(PlayGrabMontage 참고) — 몽타주 없을 때의 대체값.
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|IK")
	float IKReachHoldSeconds = 0.5f;

	// 버그 수정(사용자 지시) — 관절만 늘어나던 임시 IK를 대체. 층/대상별로 다른 몽타주를 재생해
	// 어깨 각도·다리 굽힘 등 전신 자세를 애니메이터가 직접 만들고, 기존 Two-Bone IK는 그 위에서
	// 손 위치만 정밀 보정한다.
	// 사용자 지시(2026-07-30) — 한때 물품 폭(ItemA/B/C)별로 파지 위치가 달라 EItemType별 TMap으로
	// 나눴었으나, 애니메이션을 물품 타입 구분 없이 하나로 통합 제작하기로 하여 다시 층/대상별 단일
	// 몽타주로 되돌렸다(런타임 IK 폭 보정도 도입하지 않음 — 통합 모션 하나로 3종을 모두 커버한다).
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Animation|Grab")
	TObjectPtr<UAnimMontage> GrabMontage_Shelf1F;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Animation|Grab")
	TObjectPtr<UAnimMontage> GrabMontage_Shelf2F;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Animation|Grab")
	TObjectPtr<UAnimMontage> GrabMontage_Shelf3F;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Animation|Grab")
	TObjectPtr<UAnimMontage> GrabMontage_TransportRobot;

	// 사용자 지시(2026-07-26) — 트레이 전용 애니메이션을 선반 2층과 별도로 제작해 분리.
	// 기존엔 "트레이와 선반 2층은 높이가 비슷해 하나로 공용" 전제로 GrabMontage_Shelf2FOrTray
	// 하나만 있었으나, 실제로는 트레이 전용 애니메이션이 따로 만들어져 이 프로퍼티를 신설했다.
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Animation|Grab")
	TObjectPtr<UAnimMontage> GrabMontage_Tray;

	// 애니메이터가 위 몽타주들의 타임라인에 이 이름으로 Notify를 추가하면(손이 물품/소켓에 실제로
	// 닿는 시점), 그 순간 배송로봇과의 핸드오프라면 신호를 보낸다(OnMontageNotifyBegin 참고).
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Animation|Grab")
	FName GrabContactNotifyName = TEXT("GrabContact");

	// (2026-08-04) 한때 되감기 시작 시점을 GrabReverseNotifyName이라는 별도 Notify로 분리했으나,
	// 사용자 판단으로 다시 GrabContact 하나에 합쳤다 — 접촉 포즈 유지 시간 같은 연출은 Notify를 나누는
	// 대신 애니메이션 자체의 타이밍으로 잡는 편이 단순하다. 분리 구조는 Notify 배치 순서(반드시 GrabContact
	// 뒤)라는 암묵적 제약을 만들었고, 실제로 앞에 배치돼 부착이 영영 실행되지 않는 사고로 이어졌다.

	// 그랩 애니메이션은 모두 **편도(내밀기↔당겨오기 중 한쪽)로만 제작**하고, 런타임이 GrabContact
	// Notify에서 재생 방향을 뒤집어 왕복시킨다. 애니메이션 하나 + Notify 하나로 집는 동작 전체가 완성된다.
	// 다만 애셋마다 **접촉 포즈가 타임라인의 어느 끝에 있는지가 다르다**(사용자 지시, 2026-08-05):
	//   · GrabMontage_Tray  — 프레임 0 = 접촉 포즈, 마지막 프레임 = 당겨온 자세  → 역재생으로 시작해 정재생으로 전환
	//   · 나머지 4종        — 프레임 0 = 당겨온 자세, 마지막 프레임 = 접촉 포즈  → 정재생으로 시작해 역재생으로 전환
	// 어느 쪽이든 화면상으로는 "물품을 향해 팔을 내밀기 → 잡기 → 당겨오기"로 동일하게 보인다.
	// 판정은 IsContactPoseFirstGrabMontage()에 있다.
	// 이 값은 그 왕복 전체의 재생 속도 배수(엔진 몽타주는 음수 PlayRate를 정식 지원 — AnimMontage.cpp의
	// bPlayingForward/PrevSections 처리).
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|Grab", meta = (ClampMin = "0.1"))
	float GrabMontagePlayRate = 1.f;

	// 사용자 지시(2026-08-05) — 상호작용 대상과 몸이 이 각도 이상 어긋나 있으면, 먼저 제자리 회전으로
	// 대상을 바라본 뒤에 그랩 몽타주를 시작한다. 이 값 이하면 회전 없이 즉시 시작(불필요한 미세 회전 방지).
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|Grab", meta = (ClampMin = "0.0"))
	float GrabFacingYawToleranceDegrees = 2.f;

	// 사용자 리포트(2026-08-05) — 작업 지점에서 이 반경 밖에 있으면 그랩/배치를 거부한다. 도착 판정은
	// 1cm지만 회피에 밀려 조금 흔들릴 수 있으므로 넉넉히 잡되, 웨이포인트 평균 간격(실측 약 148)보다는
	// 작아야 "옆 웨이포인트에서 집는" 오작동을 걸러낼 수 있다.
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|Grab", meta = (ClampMin = "1.0"))
	float GrabWorkLocationToleranceRadius = 100.f;

	// (2026-08-04) 한때 여기에 GrabMontageBlendOutSeconds를 두고 되감기와 동시에 블렌드 아웃을 걸었으나,
	// 정재생↔역재생 사이에 Idle이 비치는 증상의 원인이 아니었음이 확인돼 제거했다. 실제 원인은 엔진의
	// 자동 블렌드 아웃이 "몽타주 끝나기 BlendOut 시간만큼 전"에 시작된다는 점이었고, 해결은 몽타주 애셋의
	// `Blend Out Trigger Time`(0으로) 또는 `Enable Auto Blend Out`(해제) 쪽이다 —
	// HandleGrabContactReached의 상세 주석 참고.

	// Docs에 없는 구현값 — 파트너(배송로봇) 대기 중 재시도 간격.
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|WorkZone")
	float ZoneRetryIntervalSeconds = 1.f;

	// 사용자 지시(2026-08-06) — 예전엔 베이스의 하드코딩 180도/초를 그대로 썼다. 회전 중 걷기 애니메이션이
	// 붙으면서(AFactoryAgentBase::GetLocomotionSpeed 참고) 발 미끄러짐이 "각속도 대 보폭"의 비율 문제가
	// 됐고, TurnInPlaceLocomotionSpeed만으로는 맞출 수 없는 구간이 생겨 각속도도 노출한다.
	// 배송로봇(AFactoryTransportRobot)과 같은 프로퍼티 이름/카테고리를 쓴다.
	// 각도 임계값(GetTurnInPlaceAngleThresholdDegrees)은 노출하지 않는다 — 아틀라스는
	// ShouldTurnInPlaceBeforeMoving()이 false라 그 임계값을 쓰는 경로 자체를 타지 않고, 그랩 전 회전
	// 여부는 GrabFacingYawToleranceDegrees가 호출부에서 따로 판정한다.
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|Movement", meta = (ClampMin = "1.0"))
	float TurnInPlaceAngularSpeed = 180.f;

	virtual float GetTurnInPlaceAngularSpeedDegrees() const override { return TurnInPlaceAngularSpeed; }

	virtual bool IsMaintenanceDue() const override;
	virtual float GetOperationRatio() const override;
	virtual int32 GetOperationCount() const override { return OperationCount; }
	virtual void ApplyRestDecay(int32 Amount) override;
	virtual bool TryGetCarriedItemType(EItemType& OutItemType) const override;
	virtual FGuid GetCurrentAssignmentID() const override { return CurrentAssignment.AssignmentID; }
	virtual void ResumeAfterRepair() override;
	virtual URepairProgressComponent* GetRepairComponent() const override { return RepairComponent; }
	virtual void DebugForceBreakdown() override { TriggerBreakdown(); }
	virtual void OnArrivedAtDestination() override;
	virtual void OnMoveFailedPermanently() override;
	virtual void OnWorkingTick(float DeltaTime) override;
	// 안전거리/FinalHop 트레이스가 이번 트립의 짝(배송로봇)을 장애물로 오인해 접근을 멈추지 않도록 제외.
	virtual AFactoryAgentBase* GetCurrentTripPartner() const override;
	// 정비 중인 NPC(Broken)가 선반 접근을 막을 때, 대안 칸이 있으면 그리로 재할당(성공 시 true).
	virtual bool TryHandleFinalHopBrokenBlock(AFactoryAgentBase* BrokenAgent) override;
	// 버그 수정(사용자 지시, 소프트 핸드오프 폐기) — InheritedSlot이 있으면 교대로 대체 아틀라스가 From이
	// 멈춘 바로 그 슬롯/트립부터 곧장 이어받는다(존 재예약·새 슬롯 팝 없이 그 자리에서 실제 작업 위치로 이동).
	void AcceptStationAssignment(const FStationAssignment& Assignment, const FPendingSlotReservation* InheritedSlot = nullptr);
	void EvaluateRotationOrContinue();
	// 버그 수정(사용자 지시, 소프트 핸드오프 폐기) — HandoffStationAssignment가 대체 아틀라스에게 자리를
	// 넘긴 것과 동시에 호출. 배정/슬롯 상태를 즉시 비우고 대기실로 향한다(재배정 스윕을 거치지 않아
	// 다른 대기 작업으로 새지 않고 곧장 쉬러 간다).
	void HandOffCurrentAssignmentAndRest();
	bool TransferItem(AActor* Source, AActor* Destination);
	void OnAssignmentExhausted();
	void OnTaskCompleted();

	virtual void GetLifetimeReplicatedProps(TArray<FLifetimeProperty>& OutLifetimeProps) const override;

protected:
	virtual void BeginPlay() override;

private:
	float ComputeCurrentBreakdownChance() const;
	// EvaluateRotationOrContinue의 확률 롤 성공 시 / DebugForceBreakdown 강제 호출 시 공용으로 쓰는 실제 고장 처리.
	void TriggerBreakdown();
	void AttachHeldItem(ALogisticsItem* Item);
	void DetachHeldItem();

	// 버그 수정(사용자 지시) — CurrentIKHandTarget/Rotation 세팅 + 카테고리별 몽타주 재생(있으면) +
	// bIsReachingForItem 홀드까지 한 번에 처리(TransferItem의 6개 분기 공용).
	// 사용자 지시(2026-08-05) — 여기에 "상호작용 대상을 먼저 바라본다"가 추가됐다. HandTargetLocation이
	// 곧 이번에 다루는 대상(선반 슬롯 / 트레이 종점 / 배송로봇 소켓)이므로, 그 방향과 몸이 어긋나 있으면
	// 회전을 먼저 끝내고 OnTurnInPlaceCompleted에서 StartGrabMontage로 이어간다.
	void PlayGrabMontage(UAnimMontage* Montage, const FVector& HandTargetLocation);
	// 회전이 끝난(또는 애초에 필요 없던) 뒤 실제로 IK 타겟을 잡고 몽타주를 재생하는 부분.
	void StartGrabMontage(UAnimMontage* Montage, const FVector& HandTargetLocation);

	// 지정한 본의 현재(애니메이션 결과) Yaw를 그대로 쓰고 Pitch/Roll만 0으로 죽인 뒤, 손별 오프셋을
	// 로컬 축 기준으로 얹는다. 두 손 조회 함수의 공통 구현.
	FRotator BuildLevelledHandRotation(FName YawSourceBone, const FRotator& HandOffset) const;
	virtual void OnTurnInPlaceCompleted() override;
	// CurrentIKHandRotation을 액터 Yaw에 계속 맞춘다(위 프로퍼티 주석 참고).
	virtual void Tick(float DeltaTime) override;

	// 사용자 리포트(2026-08-05~06) — ContinueShelfAssignment/ContinueTrayAssignment 진입 조건.
	// "지금 이 자리에서 작업을 시작해도 되는가"를 판정하고, 이탈해 있으면 재접근까지 걸어준다.
	// false면 이번 틱은 작업을 진행하지 않는다(재시도 루프가 이어받음).
	bool EnsureAtWorkLocationOrReapproach();

	// 위 판정의 기준 좌표 — 현재 배정 기준 아틀라스 작업 좌표를 돌려주고, 산출 불가면 false.
	bool TryGetAtlasWorkLocation(FVector& OutLocation) const;
	// 사용자 지시(2026-08-05) — 도착 후 바라볼 작업 마커의 월드 위치(트레이=ItemEndMarker,
	// 선반=진행 중인 슬롯 마커). 대상이 없거나 슬롯 정보가 없으면 false.
	bool TryGetWorkMarkerLocation(FVector& OutLocation) const;

	// 층 인덱스로 선반용 몽타주 3종 중 하나를 고른다(0=1층, 마지막=3층, 그 사이=2층).
	UAnimMontage* GetShelfGrabMontage(int32 FloorIndex) const;
	// 이 몽타주가 "프레임 0 = 접촉 포즈"로 제작됐는지(true → 역재생 선행). GrabMontagePlayRate 위 주석 참고.
	// 애셋을 반대 방향으로 다시 제작하면 이 함수 하나만 고치면 된다.
	bool IsContactPoseFirstGrabMontage(const UAnimMontage* Montage) const;
	// GetMesh()->GetAnimInstance()의 OnPlayMontageNotifyBegin에 바인딩 — GrabContactNotifyName과
	// 이름이 일치하면 HandleGrabContactReached()를 호출한다.
	UFUNCTION()
	void OnMontageNotifyBegin(FName NotifyName, const FBranchingPointNotifyPayload& BranchingPointPayload);

	// 버그 수정(사용자 리포트, 2026-07-26) — BeginPlay 시점엔 GetAnimInstance()가 아직 nullptr일 수
	// 있어(스켈레탈 메시 컴포넌트의 AnimInstance 초기화가 액터 BeginPlay보다 늦게 끝나는 경우가 실기에서
	// 확인됨) 예전처럼 BeginPlay에서 한 번만 시도하면 바인딩이 조용히 스킵되고 GrabContact Notify가
	// 영원히 C++까지 안 닿는다(몽타주는 정상 재생되는데 부착/해제가 전혀 안 일어나는 증상으로 재현).
	// USkeletalMeshComponent::OnAnimInitialized(AnimInstance가 실제로 만들어질 때마다 발동)에 걸어
	// 항상 늦지 않게 바인딩한다.
	UFUNCTION()
	void BindMontageNotifyDelegate();

	// 사용자 지시(2026-07-26) — 손이 실제로 물품/소켓에 닿는 시점(GrabContact Notify, 몽타주 미배정
	// 시엔 PlayGrabMontage의 즉시 폴백)에 공통으로 해야 할 일 두 가지를 한 번에 처리: 보류해둔 시각
	// 부착/해제(PendingGrabContactAction) 실행 + 배송로봇 핸드오프였으면 완료 신호 전달. 두 경로
	// (실제 Notify / 몽타주 없음 폴백) 모두 이 함수 하나로 수렴시켜 로직 중복을 없앤다.
	void HandleGrabContactReached();

	// TransferItem이 배송로봇과의 핸드오프 분기를 탈 때만 세팅 — HandleGrabContactReached가 소비 후 비운다.
	TWeakObjectPtr<AFactoryTransportRobot> PendingHandoffNotifyRobot;

	// 사용자 지시(2026-08-05) — 대상을 바라보는 회전이 끝날 때까지 미뤄둔 그랩 정보.
	// OnTurnInPlaceCompleted가 소비하고, ResetCurrentLegProgress가 중단 시 폐기한다.
	UPROPERTY()
	TObjectPtr<UAnimMontage> PendingGrabMontage;
	FVector PendingGrabHandTarget = FVector::ZeroVector;
	bool bHasPendingGrabMontage = false;

	// 사용자 지시(2026-07-26) — 몽타주가 준비되기 전엔 TransferItem 호출 즉시 부착/해제(AttachHeldItem/
	// DetachHeldItem)했지만, 이제 실제 손이 닿는 GrabContact 시점까지 미룬다. RemainingCount/인벤토리/
	// 트립 라이프사이클 같은 장부 처리는 여전히 TransferItem에서 즉시 처리하고, 이 지연은 순수 시각
	// 요소(부착/해제/최종 스냅 위치, 배송로봇 쪽 페이로드 부착/해제 포함)에만 적용한다.
	// HandleGrabContactReached가 소비 후 비운다.
	TFunction<void()> PendingGrabContactAction;

	// 버그 수정(사용자 리포트, 2026-07-26) — ContinueShelfAssignment/ContinueTrayAssignment가 한 leg
	// 안에서 "아직 안 집음"과 "방금 건네줘서 HeldItem이 다시 비워짐"을 HeldItem 값만으로 구분하지 못해,
	// 건네주기가 GrabContact 시점에 완료돼 HeldItem이 비는 순간과 다음 재시도 틱 사이에 시차가 생기면
	// (부착/해제가 몽타주 Notify로 지연되면서 항상 발생) 그 다음 틱이 "아직 안 집음"으로 착각해 이미
	// 비어있는 슬롯을 다시 집으려다 실패 — PendingSlotReservation까지 잘못 초기화돼 영구 정지하는
	// 회귀가 있었다. 이 leg에서 이미 집었는지를 HeldItem과 별개로 추적해 재진입을 막는다. leg 완료
	// (PopNextReservedSlot 성공/OnAssignmentExhausted) 시점에 다시 false로 리셋.
	bool bHasGrabbedForCurrentLeg = false;

	// 버그 수정(사용자 리포트, 2026-08-04) — 위 bHasGrabbedForCurrentLeg의 "인계(놓기/건네기)" 절반 대응.
	// 집기 쪽만 한 번 시도로 막아뒀고 인계 쪽은 매 틱 TransferItem을 다시 불렀는데, GrabContact로
	// HeldItem이 비워진 뒤의 재호출은 TransferItem 입장에서 "손에 아무것도 없음"이라 항상 실패했다.
	// 그 실패가 leg 완료 블록보다 먼저 return을 태워 OnAssignmentExhausted에 영원히 도달하지 못했고,
	// 아틀라스 전원이 적재 직후 Working 상태로 굳은 채 대기실에도 다음 작업에도 못 가는 증상으로
	// 실기 재현됐다(선반 분기는 최상단 PendingSlotReservation 가드에서, 배송로봇 분기는
	// FindWaitingTransportRobot의 짐 보유 기대 불일치에서 각각 걸렸다). 인계도 집기와 대칭으로 leg당
	// 한 번만 시도하고, 그 뒤엔 순수하게 HeldItem이 비워지기만 기다린다.
	bool bHasDeliveredForCurrentLeg = false;

	// 버그 수정(사용자 리포트, 2026-08-04 — "아이템을 전혀 습득하지 않고 작업마커에 멈춰있음")
	// 위 두 플래그는 leg가 **정상 종료**될 때만 리셋되고 있었다. 그런데 배정이 중간에 끊기는 경로가 넷이나
	// 있다(이동 영구 실패 / 정비 중 NPC로 인한 선반칸 재할당 / 교대 핸드오프 / 배정 소진). 그 경로로
	// 빠지면 플래그가 true로 눌러붙고, 다음 배정에서 `!HeldItem && !bHasGrabbedForCurrentLeg` 검사가
	// 통과하지 못해 **집기 단계를 통째로 건너뛴다** — 그 뒤 인계 단계는 손이 비어 있으니 TransferItem이
	// 매번 실패하고, 아틀라스는 작업마커에서 영원히 멈춘다. 배정 컨텍스트가 새로 서거나 무너지는 모든
	// 지점에서 이 함수를 호출해 수명을 맞춘다.
	// 주의 — 고장(TriggerBreakdown)/수리 복귀(ResumeAfterRepair)에서는 호출하지 않는다. 그쪽은 배정을
	// 유지한 채 하던 leg를 이어서 재개하는 설계라(00_DesignPrinciples.md) 진행 상태를 보존해야 한다.
	void ResetCurrentLegProgress();

	// 버그 수정 — 슬롯은 더 이상 아틀라스가 즉흥적으로 정하지 않는다. 작업 생성 시점에 이미
	// CurrentAssignment.ReservedSlots에 예약돼 있는 큐에서 다음 슬롯을 꺼내 PendingSlotReservation에 기록한다.
	bool PopNextReservedSlot();

	// 6단계 신규 — 새 CurrentAssignment를 받은 직후 존 예약 + 첫 이동을 킥오프한다.
	void StartCurrentAssignment();
	// TrayWorkZone/ShelfIn·OutboundZone 배정을 이어간다(도착 직후, 또는 파트너 대기 재시도 중).
	void ContinueShelfAssignment();
	void ContinueTrayAssignment();
	// 버그 수정 — 거리로 근처 로봇을 추정하지 않고, 이 트립(TripTaskID)을 맡은 그 배송로봇을 정확히 찾는다.
	// 도착(Working) + 짐 보유 여부(bNeedsPayload)까지 일치해야 반환한다.
	AFactoryTransportRobot* FindWaitingTransportRobot(const FGuid& TripTaskID, bool bNeedsPayload) const;

	// 버그 수정 — 트레이/선반 핸드오프 지점에서 아틀라스와 배송로봇의 Crowd 회피가 서로를 장애물로 보고
	// 계속 피하려다 제자리에서 밀고 당겨(이동 실패 Code=1 Blocked) 목적지에 못 붙는 경우가 있었다.
	// FindWaitingTransportRobot과 달리 도착/짐 보유 여부와 무관하게 같은 트립이면 바로 찾는다(이동 중에도
	// 미리 상호 무시를 걸어둬야 하므로).
	AFactoryTransportRobot* FindTransportRobotForTrip(const FGuid& TripTaskID) const;
	// PendingSlotReservation.TripTaskID 기준으로 위 탐색 + AIController->SetAvoidanceIgnoreActor(true) 호출.
	void IgnoreTransportRobotForCurrentTrip(class AFactoryAIController* AIController);
	// 핸드오프가 끝난 뒤 상호 회피를 원복.
	void ClearTransportRobotIgnore(AFactoryTransportRobot* Robot);

	// IKReachHoldSeconds 경과 후 bIsReachingForItem을 내린다.
	void ClearIKReachFlag();

	float ZoneRetryTimer = 0.f;
	FTimerHandle IKReachTimerHandle;
	// 버그 수정 — StartCurrentAssignment의 존 예약 실패(다른 아틀라스가 점유 중)를 재시도하는 타이머.
	FTimerHandle StartAssignmentRetryTimerHandle;
};
