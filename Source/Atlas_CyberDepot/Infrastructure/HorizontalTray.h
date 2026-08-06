// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Actor.h"
#include "Components/SceneComponent.h"
#include "EventBus/FactoryEventTypes.h"
#include "HorizontalTray.generated.h"

class ALogisticsItem;
class AFactoryAgentBase;

UENUM(BlueprintType)
enum class ETrayDirection : uint8
{
	Inbound,
	Outbound
};

// Docs/06_Infrastructure.md §6 — 4단계 대상. 입출고 공통 단일 클래스, 물품은 항상 1개씩만 이동.
UCLASS()
class AHorizontalTray : public AActor
{
	GENERATED_BODY()

public:
	AHorizontalTray();

	UPROPERTY(EditAnywhere, BlueprintReadOnly)
	ETrayDirection Direction = ETrayDirection::Inbound;

	// 5단계 신규 — AStorageShelf::BoundItemType과 동일한 패턴. 이 트레이가 담당하는 물품 종류.
	UPROPERTY(EditAnywhere, BlueprintReadOnly)
	EItemType BoundItemType = EItemType::ItemA;

	UPROPERTY(Replicated, BlueprintReadOnly)
	TWeakObjectPtr<ALogisticsItem> CurrentItem;

	UPROPERTY(Replicated, BlueprintReadOnly)
	bool bIsHaltedAtEnd = false;

	UPROPERTY(Replicated, BlueprintReadOnly)
	TWeakObjectPtr<AFactoryAgentBase> WorkZoneOccupant;

	// 버그 수정 — GetTransportRobotWorkLocation()은 트레이당 좌표 하나뿐인데(슬롯처럼 여러 개가 아님)
	// 배송로봇 쪽엔 이 지점에 대한 점유 예약이 없었다. 물량이 몰려 같은 트레이로 트립이 연달아 들어오면
	// 두 번째 배송로봇이 첫 번째가 서있는 지점으로 그대로 이동을 시도해 길찾기가 영구 차단될 수 있었다.
	UPROPERTY(Replicated, BlueprintReadOnly)
	TWeakObjectPtr<AFactoryAgentBase> TransportRobotWorkZoneOccupant;

	// 버그 수정 — 아틀라스/배송로봇의 작업 위치는 물품이 실제로 멈춰서 상호작용 가능한 지점인
	// ItemEndMarker를 기준으로 계산해야 한다. 별도의 WorkMarker는 ItemEndMarker와 물리적으로
	// 동기화해야 하는 중복 컴포넌트였고, 레벨에서 둘을 다르게 배치하면 엉뚱한 위치로 이동하는
	// 버그가 생겨 제거했다.
	// 5단계 신규 — 물품이 처음 텔레포트되는 지점과, 컨베이어를 타고 이동해서 멈추는 지점은 서로 다른 지점이라 분리.
	UPROPERTY(VisibleAnywhere, Category = "Work Position")
	TObjectPtr<USceneComponent> ItemStartMarker;

	UPROPERTY(VisibleAnywhere, Category = "Work Position")
	TObjectPtr<USceneComponent> ItemEndMarker;

	// 마커 기준 작업 위치 = 정면축(Forward) 거리 하나로만 결정한다.
	// 사용자 지시(2026-08-05) — 한때 좌우축(Right) 오프셋 프로퍼티가 함께 있었으나, 그 값이 들어가는 순간
	// ItemEndMarker·아틀라스·배송로봇 세 점이 일직선에서 벗어난다(실제로 레벨 인스턴스에 100이 걸려 있었음).
	// 작업 지점은 항상 마커 정면 한 축 위에 있어야 하므로 좌우축 자체를 제거해 구조적으로 보장한다.
	// Docs에 없는 구현값 — 레벨 제작 후 실측 조정 필요.
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|WorkPosition")
	float AtlasWorkDistance = 150.f;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|WorkPosition")
	float TransportRobotWorkDistance = 300.f;

	// 사용자 지시(2026-08-06) — 선반과 동일한 검증(그쪽 주석 참고). 트레이는 지금까지 문제가 없었지만
	// 같은 방식으로 거리를 계산하므로 값이 바뀌면 똑같이 도달 불가에 빠질 수 있다.
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|WorkPosition", meta = (ClampMin = "0.0"))
	float WorkLocationNavDriftTolerance = 10.f;

	// 사용자 지시(2026-08-05) — 트레이엔 작업 지점을 나타내는 실제 컴포넌트가 없다(ItemEndMarker에서
	// 계산으로 뽑는다). 그래서 레벨에서 눈으로 확인할 방법이 없어, 웨이포인트와 같은 방식의 디버그
	// 드로우를 붙인다. 트레이 수는 적어 웨이포인트처럼 별도 타이머를 둘 필요 없이 기존 Tick에서 그린다.
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Debug")
	bool bShowDebugVisualization = true;

	FVector GetAtlasWorkLocation() const;
	FVector GetTransportRobotWorkLocation() const;

	bool TryReserveWorkZone(AFactoryAgentBase* Agent);
	void ReleaseWorkZone();

	bool TryReserveTransportRobotWorkZone(AFactoryAgentBase* Agent);
	void ReleaseTransportRobotWorkZone();

	void OnItemSpawnedAtStart(ALogisticsItem* Item);
	void OnItemPlacedByAtlas(ALogisticsItem* Item);
	void TickConveyance(float DeltaTime);
	void OnItemReachedEnd();
	void OnItemCleared();

	virtual void GetLifetimeReplicatedProps(TArray<FLifetimeProperty>& OutLifetimeProps) const override;
	virtual void Tick(float DeltaTime) override;
	// 작업 지점 도달 가능성 검증(ValidateWorkLocationReachable)을 시작 시 한 번 수행한다.
	virtual void BeginPlay() override;

private:
	FVector ComputeWorkLocation(float DepthOffset) const;

	// ItemEndMarker(흰색) + 아틀라스 작업 지점(파랑) + 배송로봇 작업 지점(빨강)을 그린다. 각 지점이
	// 점유 중이면 웨이포인트와 동일하게 초록으로 바뀐다.
	void DrawWorkLocationDebug() const;

	// Docs에 없는 구현값: 컨베이어 이동 속도
	UPROPERTY(EditAnywhere)
	float ConveySpeedUnitsPerSecond = 100.f;
};
