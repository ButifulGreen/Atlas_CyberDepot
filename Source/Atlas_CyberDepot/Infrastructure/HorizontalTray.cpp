// Copyright Epic Games, Inc. All Rights Reserved.

#include "Infrastructure/HorizontalTray.h"
#include "Infrastructure/LogisticsItem.h"
#include "Infrastructure/LogisticsItemSpawner.h"
#include "Agent/FactoryAgentBase.h"
#include "Kismet/GameplayStatics.h"
#include "Net/UnrealNetwork.h"
#include "DrawDebugHelpers.h"
#include "Atlas_CyberDepot.h"

AHorizontalTray::AHorizontalTray()
{
	PrimaryActorTick.bCanEverTick = true;
	bReplicates = true;

	USceneComponent* TrayRoot = CreateDefaultSubobject<USceneComponent>(TEXT("TrayRoot"));
	RootComponent = TrayRoot;

	ItemStartMarker = CreateDefaultSubobject<USceneComponent>(TEXT("ItemStartMarker"));
	ItemStartMarker->SetupAttachment(TrayRoot);

	ItemEndMarker = CreateDefaultSubobject<USceneComponent>(TEXT("ItemEndMarker"));
	ItemEndMarker->SetupAttachment(TrayRoot);
}

void AHorizontalTray::BeginPlay()
{
	Super::BeginPlay();

	if (!ItemEndMarker)
	{
		UE_LOG(LogFactoryDispatch, Error, TEXT("[Tray] %s ItemEndMarker가 없음 — 작업 지점 계산 불가"), *GetName());
		return;
	}

	ValidateWorkLocationReachable(this, GetAtlasWorkLocation(), GetName(), TEXT("아틀라스 작업 지점"), WorkLocationNavDriftTolerance);
	ValidateWorkLocationReachable(this, GetTransportRobotWorkLocation(), GetName(), TEXT("배송로봇 작업 지점"), WorkLocationNavDriftTolerance);
}

FVector AHorizontalTray::ComputeWorkLocation(float DepthOffset) const
{
	// 버그 수정 — 아틀라스/배송로봇이 실제로 물품과 상호작용하는 지점은 항상 ItemEndMarker다
	// (Inbound는 여기서 집고, Outbound는 여기에 놓는다 — OnItemPlacedByAtlas 참고).
	// 정면축 하나만 쓰므로 마커·아틀라스·배송로봇은 항상 한 직선 위에 놓인다.
	return ItemEndMarker->GetComponentLocation() + GetActorForwardVector() * DepthOffset;
}

FVector AHorizontalTray::GetAtlasWorkLocation() const
{
	return ComputeWorkLocation(AtlasWorkDistance);
}

FVector AHorizontalTray::GetTransportRobotWorkLocation() const
{
	return ComputeWorkLocation(TransportRobotWorkDistance);
}

void AHorizontalTray::Tick(float DeltaTime)
{
	Super::Tick(DeltaTime);
	TickConveyance(DeltaTime);
	DrawWorkLocationDebug();
}

void AHorizontalTray::DrawWorkLocationDebug() const
{
	if (!bShowDebugVisualization)
	{
		return;
	}

	UWorld* World = GetWorld();
	if (!World || !ItemEndMarker)
	{
		// 매 프레임 호출이라 Verbose로만 남긴다 — ItemEndMarker는 기본 서브오브젝트라 정상적으론 발생 불가.
		UE_LOG(LogTemp, Verbose, TEXT("AHorizontalTray::DrawWorkLocationDebug: World 또는 ItemEndMarker가 없어 건너뜀 (%s)"), *GetName());
		return;
	}

	// 두 작업 지점 모두 이 마커에서 계산된다(ComputeWorkLocation) — 기준점을 같이 그려야 오프셋이 보인다.
	const FVector MarkerLocation = ItemEndMarker->GetComponentLocation();
	DrawDebugSphere(World, MarkerLocation, 20.f, 8, FColor::White, false, -1.f, 0, 2.f);

	// LifeTime -1 = 한 프레임만 유지(매 Tick 다시 그리므로 누적되지 않는다).
	auto DrawWorkPoint = [World, &MarkerLocation](const FVector& WorkLocation, const FColor& BaseColor, bool bOccupied)
	{
		const FColor Color = bOccupied ? FColor::Green : BaseColor;
		DrawDebugSphere(World, WorkLocation, 30.f, 8, Color, false, -1.f, 0, 2.f);
		// 마커까지의 선 = 설정한 작업 거리(AtlasWorkDistance/TransportRobotWorkDistance)를 눈으로 확인.
		DrawDebugLine(World, MarkerLocation, WorkLocation, Color, false, -1.f, 0, 2.f);
		// 로봇이 도착 후 바라보게 되는 방향(마커 쪽).
		const FVector ToMarker = (MarkerLocation - WorkLocation).GetSafeNormal();
		DrawDebugDirectionalArrow(World, WorkLocation, WorkLocation + ToMarker * 60.f, 40.f, Color, false, -1.f, 0, 3.f);
	};

	DrawWorkPoint(GetAtlasWorkLocation(), FColor::Blue, WorkZoneOccupant.IsValid());
	DrawWorkPoint(GetTransportRobotWorkLocation(), FColor::Red, TransportRobotWorkZoneOccupant.IsValid());
}

bool AHorizontalTray::TryReserveWorkZone(AFactoryAgentBase* Agent)
{
	if (!Agent || WorkZoneOccupant.IsValid())
	{
		return false;
	}

	WorkZoneOccupant = Agent;
	return true;
}

void AHorizontalTray::ReleaseWorkZone()
{
	WorkZoneOccupant.Reset();
}

bool AHorizontalTray::TryReserveTransportRobotWorkZone(AFactoryAgentBase* Agent)
{
	if (!Agent || TransportRobotWorkZoneOccupant.IsValid())
	{
		return false;
	}

	TransportRobotWorkZoneOccupant = Agent;
	return true;
}

void AHorizontalTray::ReleaseTransportRobotWorkZone()
{
	TransportRobotWorkZoneOccupant.Reset();
}

void AHorizontalTray::OnItemSpawnedAtStart(ALogisticsItem* Item)
{
	if (!Item)
	{
		return;
	}

	Item->SetActorLocation(ItemStartMarker->GetComponentLocation());
	CurrentItem = Item;
	bIsHaltedAtEnd = false;
}

void AHorizontalTray::OnItemPlacedByAtlas(ALogisticsItem* Item)
{
	if (!Item)
	{
		return;
	}

	// Outbound 전용 — 로봇 손에서 분리된 자리 그대로 두지 않고 컨베이어 종점(End)에 명시적으로 스냅한다.
	Item->SetActorLocation(ItemEndMarker->GetComponentLocation());
	CurrentItem = Item;
	bIsHaltedAtEnd = false;
}

void AHorizontalTray::TickConveyance(float DeltaTime)
{
	if (!HasAuthority() || bIsHaltedAtEnd || !CurrentItem.IsValid())
	{
		return;
	}

	ALogisticsItem* Item = CurrentItem.Get();

	// Inbound는 Start에서 생성돼 End로, Outbound는 End에서 놓여 Start로 — 서로 반대 방향으로 흘러간다.
	const FVector TargetLocation = (Direction == ETrayDirection::Inbound)
		? ItemEndMarker->GetComponentLocation()
		: ItemStartMarker->GetComponentLocation();

	const FVector NewLocation = FMath::VInterpConstantTo(Item->GetActorLocation(), TargetLocation, DeltaTime, ConveySpeedUnitsPerSecond);
	Item->SetActorLocation(NewLocation);

	if (FVector::DistSquared(NewLocation, TargetLocation) <= KINDA_SMALL_NUMBER)
	{
		OnItemReachedEnd();
	}
}

void AHorizontalTray::OnItemReachedEnd()
{
	bIsHaltedAtEnd = true;

	// 버그 수정 — ALogisticsItemSpawner::ReturnItem이 만들어져 있었지만 어디서도 호출되지 않아, Outbound
	// 트레이 종점에 도착한 물품이 영원히 남고(회수 로직 없음) 풀도 계속 줄어들다 결국 TryAcquireItem이
	// 실패하기 시작했다. 실차량 연동 전까지는 여기서 즉시 풀로 반납해 "출고 완료(차량이 수거)"로 취급한다.
	if (Direction == ETrayDirection::Outbound && CurrentItem.IsValid())
	{
		ALogisticsItem* Item = CurrentItem.Get();

		TArray<AActor*> FoundSpawners;
		UGameplayStatics::GetAllActorsOfClass(GetWorld(), ALogisticsItemSpawner::StaticClass(), FoundSpawners);
		for (AActor* Actor : FoundSpawners)
		{
			if (ALogisticsItemSpawner* Spawner = Cast<ALogisticsItemSpawner>(Actor))
			{
				Spawner->ReturnItem(Item);
				break;
			}
		}

		OnItemCleared();
	}
}

void AHorizontalTray::OnItemCleared()
{
	CurrentItem.Reset();
	bIsHaltedAtEnd = false;
}

void AHorizontalTray::GetLifetimeReplicatedProps(TArray<FLifetimeProperty>& OutLifetimeProps) const
{
	Super::GetLifetimeReplicatedProps(OutLifetimeProps);

	DOREPLIFETIME(AHorizontalTray, CurrentItem);
	DOREPLIFETIME(AHorizontalTray, bIsHaltedAtEnd);
	DOREPLIFETIME(AHorizontalTray, WorkZoneOccupant);
	DOREPLIFETIME(AHorizontalTray, TransportRobotWorkZoneOccupant);
}
