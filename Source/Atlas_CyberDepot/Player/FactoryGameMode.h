// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "GameFramework/GameModeBase.h"
#include "FactoryGameMode.generated.h"

// Docs/02_Multiplayer_RPC.md §2 — 8단계. AMSmartFactoryManager를 GameStateClass로 처음 연결한다.
// 버그 수정(2026-08-06) — 원래 AGameMode였는데 GameStateClass인 AMSmartFactoryManager는
// AGameStateBase 파생이라 엔진이 시작 시 "Mixing AGameStateBase with AGameMode is not
// compatible" Error를 냈다. AGameMode가 굴리는 MatchState(WaitingToStart -> InProgress -> ...)를
// 복제해둘 자리가 AGameStateBase엔 없기 때문이다.
// 이 프로젝트는 라운드/승패 없이 상시 가동되는 시뮬레이터라 매치 상태 머신을 쓰지 않는다
// (ReadyToStartMatch/HandleMatchHasStarted 등을 하나도 override하지 않고, 생성자에서 클래스
// 3종만 지정한다). 그래서 GameState를 AGameState로 올리는 대신 GameMode를 AGameModeBase로
// 내려 맞춘다 — 안 쓰는 상태 머신이 따라오지 않고, 이미 파생 블루프린트가 있는
// AMSmartFactoryManager의 리페어런팅도 피할 수 있다.
UCLASS()
class AFactoryGameMode : public AGameModeBase
{
	GENERATED_BODY()

public:
	AFactoryGameMode();
};
