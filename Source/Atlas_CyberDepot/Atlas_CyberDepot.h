// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"

// 로봇 오케스트레이션(존 예약/파트너 매칭/이동 완료)이 조용히 멈추는 지점을 진단하기 위한 전용 카테고리.
// LogTemp와 분리해 아웃풋 로그에서 필터링할 수 있게 한다.
DECLARE_LOG_CATEGORY_EXTERN(LogFactoryDispatch, Log, All);

// 사용자 지시(2026-08-06) — 인프라(선반/트레이)가 계산한 작업 지점이 로봇이 실제로 설 수 있는 자리인지
// 시작 시 한 번 검증한다.
//
// 배경: 선반의 AtlasWorkDistance가 50이던 시절, 캡슐 반경(17)만 보면 충분해 보였지만 실제로는 선반 폭에
// 가려 아틀라스가 그 지점에 도달할 수 없었다. 증상은 런타임에 "이동은 계속하는데 도착 판정이 안 나는" 형태로만
// 드러나 원인을 찾는 데 오래 걸렸다(강제 재탐색 무한 루프, Blocked 반복). 내비메시는 에이전트 반경만큼
// 안쪽으로 깎여 생성되므로, 요청 좌표를 내비메시에 투영해보면 "로봇 중심이 설 수 있는 자리인가"를 바로 알 수 있다.
//
// 투영이 아예 실패하거나 수평 오차가 Tolerance를 넘으면 Error 로그를 남기고 false. 세로(Z) 오차는 무시한다 —
// 작업 지점 Z는 인프라 액터 원점에서 오므로 바닥 높이와 원래 다르다(경로는 어차피 내비메시 위로 잡힌다).
//
// NavigationSystem 의존을 헤더로 새지 않게 선언만 두고 정의는 Atlas_CyberDepot.cpp에 있다.
bool ValidateWorkLocationReachable(const UObject* WorldContextObject, const FVector& WorkLocation, const FString& OwnerName, const FString& PointName, float HorizontalTolerance);
