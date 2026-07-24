// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Actor.h"
#include "DockingPoint.generated.h"

class AFactoryAgentBase;

// Docs/06_Infrastructure.md §6 — 4단계 대상.
// 예약 로직(TryReserve/Release, GridIndex)은 웨이포인트 기반 동적 탐색으로 대체돼 삭제됨(2026-07-24,
// Docs/14_OpenIssues.md 참고). bOccupied/OccupyingAgent는 Replicated라 RPC 정리와 함께 v1.0.0 직전 정리.
UCLASS()
class ADockingPoint : public AActor
{
	GENERATED_BODY()

public:
	ADockingPoint();

	UPROPERTY(Replicated, BlueprintReadOnly)
	bool bOccupied = false;

	UPROPERTY(Replicated, BlueprintReadOnly)
	TWeakObjectPtr<AFactoryAgentBase> OccupyingAgent;

	virtual void GetLifetimeReplicatedProps(TArray<FLifetimeProperty>& OutLifetimeProps) const override;
};
