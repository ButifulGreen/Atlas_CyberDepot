// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Actor.h"
#include "Components/SceneComponent.h"
#include "EventBus/FactoryEventTypes.h"
#include "StorageShelf.generated.h"

class ALogisticsItem;
class AFactoryAgentBase;

// Docs/07_TaskAssignment.md §7에서 정의되지만 TransferZoneOccupancy가 참조하므로 여기서 함께 정의
UENUM(BlueprintType)
enum class EWorkZoneType : uint8
{
	ShelfInboundZone,
	ShelfOutboundZone,
	TrayWorkZone
};

USTRUCT(BlueprintType)
struct FShelfSlot
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadOnly)
	TWeakObjectPtr<ALogisticsItem> OccupyingItem;

	UPROPERTY(BlueprintReadOnly)
	FDateTime EnteredTimestamp;

	UPROPERTY(BlueprintReadOnly)
	bool bReservedForInbound = false;

	UPROPERTY(BlueprintReadOnly)
	bool bReservedForOutbound = false;
};

// 5단계 신규 — 27개(3층×9칸) 물품 슬롯 위치를 BP에서 각각 손으로 배치하기 위한 마커.
// 배열 순서가 아니라 이 컴포넌트 자신이 들고 있는 FloorIndex/SlotIndex로 식별해서,
// BP에서 몇 개를 어떤 순서로 추가하든 안전하게 매칭한다.
UCLASS(ClassGroup = (Infrastructure), meta = (BlueprintSpawnableComponent))
class UStorageSlotMarkerComponent : public USceneComponent
{
	GENERATED_BODY()

public:
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Storage Slot")
	int32 FloorIndex = 0;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Storage Slot")
	int32 SlotIndex = 0;
};

// Docs/06_Infrastructure.md §6 — 4단계 대상. 기차형 좌/우 분리 구조, 3층×9칸 고정.
// 좌/우 구역 예약 함수는 문서상 AFactoryAtlasRobot*이지만 그 클래스가 5단계에 있어
// 지금은 멤버(InboundZoneOccupants 등)와 동일한 AFactoryAgentBase*로 받는다.
UCLASS()
class AStorageShelf : public AActor
{
	GENERATED_BODY()

public:
	AStorageShelf();

	static constexpr int32 NumFloors = 3;
	static constexpr int32 NumSlotsPerFloor = 9;

	UPROPERTY(EditAnywhere, BlueprintReadOnly)
	EItemType BoundItemType = EItemType::ItemA;

	UPROPERTY(Replicated, BlueprintReadOnly)
	TArray<FShelfSlot> Slots;

	// Docs/00_DesignPrinciples.md 스펙 이탈(승인됨) — 원래 "좌/우 구역 아틀라스 1대 고정"이었으나,
	// 에디터에서 조정 가능한 동시 진입 수로 확장. 1로 두면 기존 동작과 동일.
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|WorkZone")
	int32 MaxConcurrentAtlas = 4;

	// TArray<TWeakObjectPtr<T>>는 UHT가 블루프린트 노출을 지원하지 않아 BlueprintReadOnly 제외.
	UPROPERTY(Replicated)
	TArray<TWeakObjectPtr<AFactoryAgentBase>> InboundZoneOccupants;

	UPROPERTY(Replicated)
	TArray<TWeakObjectPtr<AFactoryAgentBase>> OutboundZoneOccupants;

	// 버그 수정 — 배송로봇/아틀라스 전용 고정 도킹 웨이포인트(슬롯·존마다 사람이 미리 지정)를 예전엔 여기
	// 뒀었다. 슬롯 27개 중 일부만 배선되면 나머지가 조용히 직행하는 등 근본적으로 취약해서 제거했다 —
	// 이제 AFactoryAgentBase::TryRequestWaypointRoute(nullptr, 마커좌표)가 목표 마커에 가장 가깝고
	// 실제로 도달 가능한 웨이포인트를 매번 동적으로 찾는다(Docs/08_Navigation.md §8-B).
	bool IsZoneFull(EWorkZoneType ZoneType) const;

	// 5단계 신규 — 마커 기준 선반 정면축 하나만 사용, 입고는 +방향/출고는 -방향으로 이 거리만큼 이동.
	// 아틀라스/운송로봇마다 값이 다르다(운송로봇이 더 멀리). Docs에 없는 구현값 — 레벨 제작 후 실측 조정 필요.
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|WorkPosition")
	float AtlasWorkDistance = 150.f;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|WorkPosition")
	float TransportRobotWorkDistance = 300.f;

	// 사용자 지시(2026-08-06) — 위 두 거리가 너무 짧으면 작업 지점이 선반 폭 안쪽에 찍혀 로봇이 물리적으로
	// 도달할 수 없다(실측: 50이면 불가, 80이면 가능). 시작 시 각 지점을 내비메시에 투영해 이 값보다 많이
	// 벗어나면 Error를 남긴다 — 런타임에 원인 불명으로 굳는 대신 레벨 로드 직후에 드러나게 한다.
	// 최종 홉 도착 반경이 1cm라 사실상 오차가 없어야 하지만, 내비메시 타일 해상도만큼의 오차는 정상이라 여유를 둔다.
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|WorkPosition", meta = (ClampMin = "0.0"))
	float WorkLocationNavDriftTolerance = 10.f;

	// 지정한 (FloorIndex, SlotIndex) 마커의 월드 트랜스폼. 마커를 못 찾으면 선반 자신의 트랜스폼으로 대체.
	FTransform GetSlotMarkerTransform(int32 FloorIndex, int32 SlotIndex) const;

	// ZoneType(Inbound=+/Outbound=-)에 맞춰 마커에서 선반 정면축으로 각자의 작업거리만큼 뗀 월드 위치.
	FVector GetAtlasWorkLocation(int32 FloorIndex, int32 SlotIndex, EWorkZoneType ZoneType) const;
	FVector GetTransportRobotWorkLocation(int32 FloorIndex, int32 SlotIndex, EWorkZoneType ZoneType) const;

	bool TryReserveInboundZone(AFactoryAgentBase* Atlas);
	// 버그 수정 — 동시 다수 점유(MaxConcurrentAtlas)로 바뀌면서 "누가" 반납하는지가 필요해져 인자 추가.
	void ReleaseInboundZone(AFactoryAgentBase* Atlas);
	bool TryReserveOutboundZone(AFactoryAgentBase* Atlas);
	void ReleaseOutboundZone(AFactoryAgentBase* Atlas);

	bool TryReserveEmptySlot(int32& OutFloorIndex, int32& OutSlotIndex);
	bool TryReserveOldestOccupiedSlot(int32& OutFloorIndex, int32& OutSlotIndex, ALogisticsItem*& OutItem);
	void ConfirmInbound(int32 FloorIndex, int32 SlotIndex, ALogisticsItem* Item);
	void ConfirmOutboundRemoved(int32 FloorIndex, int32 SlotIndex);
	// 버그 수정(회피 재설계, 선반칸 재할당용) — ConfirmInbound/ConfirmOutboundRemoved는 항상 확정(물품
	// 실제 이동)까지 같이 하는데, 정비 중인 NPC가 접근을 막아 다른 칸으로 옮겨갈 때는 확정 없이 예약만
	// 취소해야 한다. 반드시 대체 칸을 먼저 확보한 뒤에만 호출할 것 — 반납부터 하면 그 사이 다른 입고
	// 작업이 이 칸을 채갈 수 있다.
	void ReleaseSlotReservation(int32 FloorIndex, int32 SlotIndex, bool bWasInbound);

	// 6단계 신규 — 슬롯 예약(ReserveNextSlot)과 실제 인출(TransferItem)이 시점상 분리되면서,
	// 예약 시점에 받았던 아이템 포인터를 나중에 다시 조회할 수 있어야 해서 추가.
	ALogisticsItem* GetItemAt(int32 FloorIndex, int32 SlotIndex) const;

	void TransferZoneOccupancy(EWorkZoneType ZoneType, AFactoryAgentBase* From, AFactoryAgentBase* To);

	virtual void GetLifetimeReplicatedProps(TArray<FLifetimeProperty>& OutLifetimeProps) const override;

protected:
	virtual void BeginPlay() override;

private:
	static int32 ToSlotArrayIndex(int32 FloorIndex, int32 SlotIndex);

	FVector ComputeWorkLocation(const FVector& MarkerLocation, EWorkZoneType ZoneType, float DepthOffset) const;

	// 모든 칸의 아틀라스/배송로봇 작업 지점이 내비메시 위에 있는지 시작 시 한 번 검사(WorkLocationNavDriftTolerance 참고).
	void ValidateWorkLocations() const;

	// BeginPlay에서 자식 컴포넌트 중 UStorageSlotMarkerComponent만 모아 캐싱
	UPROPERTY()
	TArray<TObjectPtr<UStorageSlotMarkerComponent>> SlotMarkers;
};
