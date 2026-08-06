// Copyright Epic Games, Inc. All Rights Reserved.

#include "Atlas_CyberDepot.h"
#include "Modules/ModuleManager.h"
#include "NavigationSystem.h"
#include "Engine/Engine.h"

IMPLEMENT_PRIMARY_GAME_MODULE( FDefaultGameModuleImpl, Atlas_CyberDepot, "Atlas_CyberDepot" );

DEFINE_LOG_CATEGORY(LogFactoryDispatch);

bool ValidateWorkLocationReachable(const UObject* WorldContextObject, const FVector& WorkLocation, const FString& OwnerName, const FString& PointName, float HorizontalTolerance)
{
	UWorld* World = GEngine ? GEngine->GetWorldFromContextObject(WorldContextObject, EGetWorldErrorMode::ReturnNull) : nullptr;
	UNavigationSystemV1* NavSys = FNavigationSystem::GetCurrent<UNavigationSystemV1>(World);
	if (!NavSys)
	{
		UE_LOG(LogFactoryDispatch, Warning, TEXT("[Nav] %s의 %s 도달 가능성 검증 생략 — NavigationSystem을 찾을 수 없음"), *OwnerName, *PointName);
		return false;
	}

	// 세로 탐색 범위를 넉넉히 잡는다 — 작업 지점 Z는 인프라 액터 원점 기준이라 바닥과 100 이상 벌어질 수 있다
	// (실측: 선반 원점 Z=-27.7, 트레이 Z=133.5, 바닥 Z≈2). 수평 범위는 판정 자체를 흐리지 않게 좁게 둔다.
	const FVector QueryExtent(HorizontalTolerance + 1.f, HorizontalTolerance + 1.f, 500.f);

	FNavLocation Projected;
	if (!NavSys->ProjectPointToNavigation(WorkLocation, Projected, QueryExtent))
	{
		UE_LOG(LogFactoryDispatch, Error,
			TEXT("[Nav] %s의 %s(%s)가 내비메시 위가 아님 — 로봇이 이 지점에 설 수 없다. 작업 거리를 늘리거나 배치를 확인할 것"),
			*OwnerName, *PointName, *WorkLocation.ToString());
		return false;
	}

	// 내비메시는 에이전트 반경만큼 장애물에서 안쪽으로 깎여 생성된다. 따라서 수평 오차가 크다는 것은
	// "요청한 좌표가 로봇이 설 수 없는 자리(장애물 안쪽)이고, 가장 가까운 설 수 있는 자리는 저만큼 떨어져 있다"는 뜻이다.
	const float HorizontalDrift = FVector::Dist2D(WorkLocation, Projected.Location);
	if (HorizontalDrift > HorizontalTolerance)
	{
		UE_LOG(LogFactoryDispatch, Error,
			TEXT("[Nav] %s의 %s(%s)가 내비메시에서 수평으로 %.1f 벗어나 있음(허용 %.1f) — 장애물 안쪽일 가능성이 높다. 가장 가까운 유효 지점=%s"),
			*OwnerName, *PointName, *WorkLocation.ToString(), HorizontalDrift, HorizontalTolerance, *Projected.Location.ToString());
		return false;
	}

	return true;
}
