// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "DetourCrowdAIController.h"
#include "FactoryAIController.generated.h"

// Docs/04_Agent_AI.md §4, Docs/08_Navigation.md §8 — 2단계(스켈레톤) 대상.
UCLASS()
class AFactoryAIController : public ADetourCrowdAIController
{
	GENERATED_BODY()

public:
	// v1.0.0 정리(2026-07-30) — QueryFilterClass 제거. 이 프로퍼티가 쓰라고 만들어졌던
	// FactoryNavQueryFilters/FactoryNavAreas는 웨이포인트 그래프 도입 때 이미 삭제됐고,
	// BP_FactoryAIController_Robot/NPC 양쪽 모두 값이 None임을 확인해 실제로는 항상
	// SetNavigationFilter(nullptr)를 넘기고 있었다(= 엔진 기본 필터).

	virtual void OnMoveCompleted(FAIRequestID RequestID, const FPathFollowingResult& Result) override;

	// bPreciseArrival — 작업 지점(선반 슬롯/트레이/배송로봇 앞)으로 가는 최종 홉처럼 정지 위치 자체가
	// 결과물인 이동이면 true. 그래프 웨이포인트를 스쳐 지나가는 중간 홉은 false(기본).
	void RequestMoveWithFilter(const FVector& Destination, bool bPreciseArrival = false);

	// Crowd Avoidance에서 TargetActor를 상호 무시(bIgnore=true) 또는 재고려 대상으로 토글
	void SetAvoidanceIgnoreActor(AActor* TargetActor, bool bIgnore);

	// 버그 수정 — 이동 실패 시 아무 복구가 없어 에이전트가 Moving에 영구히 멈추는 문제가 있었다.
	// Blocked 등 진짜 길찾기 실패에 한해 같은 목적지로 자동 재시도한다(Docs에 없는 구현값).
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|Movement")
	int32 MaxMoveRetryAttempts = 3;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|Movement")
	float MoveRetryDelaySeconds = 1.f;

	// 버그 수정(사용자 지시) — 도착 판정에 에이전트 캡슐 반경이 포함되면 몸 일부만 목표에 걸쳐도
	// "도착"으로 처리돼, 웨이포인트 중앙까지 못 가고 회전하는 문제가 있었다(NPC/아틀라스/배송로봇 공용
	// 함수라 셋 다 영향). 이 값(작을수록 정밀)까지 로봇 중심이 실제로 다가가야 도착으로 인정한다.
	// 그래프를 스쳐 지나가는 중간 홉용 — 여기서 과하게 정밀도를 올리면 홉마다 감속·정지가 생긴다.
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|Movement")
	float MoveAcceptanceRadius = 10.f;

	// 사용자 지시(2026-08-05) — 작업 지점 도착 판정 범위가 10cm면 작업 시작 위치가 눈에 띄게 흔들린다.
	// 최종 홉(= 실제로 멈춰서 작업하는 지점)에만 적용하는 정밀 반경. 중간 홉까지 이 값으로 조이면
	// DetourCrowd의 도착 감속(반경의 2배 구간에서 속도가 0으로 수렴)과 맞물려 홉마다 기어들어가게 된다.
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|Movement", meta = (ClampMin = "0.1"))
	float PreciseMoveAcceptanceRadius = 1.f;

private:
	// Crowd 회피 그룹 비트 중 정비 접근 시 상호 무시 용도로 예약한 비트
	static constexpr int32 MaintenanceIgnoreAvoidanceGroup = 1 << 7;

	void RetryLastMove();

	FVector LastRequestedDestination = FVector::ZeroVector;
	// RetryLastMove가 원래 요청과 같은 정밀도로 재시도하도록 함께 기억한다.
	bool bLastRequestedPreciseArrival = false;
	int32 MoveFailureRetryCount = 0;
	FTimerHandle MoveRetryTimerHandle;
};
