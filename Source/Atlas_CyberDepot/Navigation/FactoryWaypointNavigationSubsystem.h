// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "Subsystems/WorldSubsystem.h"
#include "EventBus/FactoryEventTypes.h"
#include "FactoryWaypointNavigationSubsystem.generated.h"

class AFactoryNavWaypoint;
class AFactoryAgentBase;

// Docs/08_Navigation.md — 웨이포인트 그래프 탐색 전용 유틸리티(상태 없음). 예약 상태는
// AFactoryNavWaypoint 자신이 들고 있으므로, 이 서브시스템은 레벨의 웨이포인트 목록 캐싱 +
// 탐색 함수만 제공한다(그래프를 중앙에서 관리하는 매니저가 아니다).
UCLASS()
class UFactoryWaypointNavigationSubsystem : public UWorldSubsystem
{
	GENERATED_BODY()

public:
	AFactoryNavWaypoint* FindNearestWaypoint(const FVector& Location, EActorType AgentType) const;

	// FindPathFromNearestReachable의 시작점 후보 루프가 **1순위로 시도할 노드**. 그 루프와 동일한 필터
	// (타입 사용 가능 + 나가는 간선 존재)를 적용한 최근접 노드다.
	// 사용자 지적(2026-08-07) — 호출부가 "앵커가 정상인가"를 절대 거리로 판정하면 오탐이 난다. 아틀라스
	// 작업구역은 자유 이동 영역이라 그래프 노드가 없어서, 마커에서 첫 노드까지 수백 유닛인 게 정상이기
	// 때문이다. 판정해야 할 것은 거리가 아니라 **후보 루프가 밀렸는가**이고, 그건 "채택된 앵커가 이 함수의
	// 결과와 다른가"로 정확히 표현된다.
	AFactoryNavWaypoint* FindNearestStartCandidate(const FVector& Location, EActorType AgentType) const;

	// 점유 중이거나(RequestingAgent 자신이 점유한 노드는 예외) AgentType이 못 쓰는 노드는
	// 후보에서 제외한 다익스트라. 경로 없으면 false.
	// 버그 수정(사용자 지시) — bIgnoreOccupancy=true면 점유 체크를 건너뛴다. "지금 당장 갈 수 있는지"가
	// 아니라 "점유만 아니었다면 구조적으로 도달 가능한지"를 묻는 순수 위상 확인 용도(아래 두 함수의
	// "가장 가까운 후보가 막혀도 더 먼 후보로 갈아타지 않고 기다리기" 판단에 사용).
	bool FindPath(AFactoryNavWaypoint* Start, AFactoryNavWaypoint* Target, AFactoryAgentBase* RequestingAgent, TArray<AFactoryNavWaypoint*>& OutRoute, bool bIgnoreOccupancy = false) const;

	// 버그 수정 — 최근접 웨이포인트 단 하나만 시작점으로 시도하면, 마커 진입 전용으로 나가는 연결이 없는
	// 노드(Docs/08_Navigation.md의 Inbound "탈출 지점")가 우연히 가장 가까울 때 경로 탐색이 영구 실패했다.
	// 가까운 순서대로 후보를 넘어가며 실제로 Target까지 경로가 나오는 시작점을 찾는다.
	// 버그 수정(사용자 지시) — 가장 가까운 후보(Outbound 우선)가 점유 경합으로만 막혀 있으면(점유를
	// 무시하면 구조적으로 뚫려있으면) 더 먼 후보로 갈아타지 않고 정직하게 실패를 반환한다 — 호출부의
	// 기존 1초 재시도가 매번 이 후보를 다시 1순위로 시도하므로 결과적으로 "이 후보가 풀릴 때까지 기다림"이
	// 된다. 설계상 진짜 막다른 길(점유를 무시해도 도달 불가)일 때만 다음 후보로 넘어간다.
	// bIgnoreOccupancy=true(재귀적으로 넘어오는 순수 위상 확인 모드)일 때는 이 "기다림" 판단 자체가
	// 의미 없으므로(이미 점유를 무시하고 있음) 원래의 단순 폴백(실패 시 다음 후보)으로 동작한다.
	// 버그 수정(사용자 리포트, 2026-08-07) — FixedStartWaypoint를 주면 후보 탐색을 건너뛰고 그 노드를
	// 시작점으로 확정한다. 아래 후보 정렬은 GetDirectionalTier(Outbound 우선)가 거리보다 앞서기 때문에,
	// **그래프 한복판에서 재탐색할 때** 로봇이 서 있는 노드 대신 멀리 있는 Outbound 노드가 Route[0]으로
	// 뽑혔다. 그 결과 곧바로 Route[1]로 MoveTo가 걸려 격자를 가로질러(연결되지 않은 노드로 대각선 직행)
	// 이동했다(실측: Transport-03이 X=2050,Y=-1300 부근에서 X=1750,Y=-1050으로 직행). 이 정렬은
	// "작업 마커에서 올바른 레인으로 이탈"하는 상황을 위한 것이라 그래프 이동 중에는 적용하면 안 된다 —
	// 그때의 시작점은 고민할 여지 없이 "지금 밟고 있는 노드"다.
	// bLogFailure=false는 아래 FindPathToNearestMarkerWaypoint가 이 함수를 목표 후보마다 반복 호출할 때
	// 쓴다 — 그 경우 개별 후보의 실패는 정상 진행이라, 최종 실패 한 줄만 바깥에서 남긴다.
	bool FindPathFromNearestReachable(const FVector& Location, AFactoryNavWaypoint* Target, AFactoryAgentBase* RequestingAgent, TArray<AFactoryNavWaypoint*>& OutRoute, bool bIgnoreOccupancy = false, AFactoryNavWaypoint* FixedStartWaypoint = nullptr, bool bLogFailure = true) const;

	// 버그 수정 — 목표 쪽도 대칭이 필요하다. 선반/트레이 슬롯마다 사람이 미리 지정해둔 고정 도킹 참조는
	// 슬롯 27개 중 몇 개만 배선되면 나머지가 전부 조용히 직행하는 등 근본적으로 취약했다. MarkerLocation에
	// 가까운 순서대로 웨이포인트를 목표 후보로 시도해(FindPathFromNearestReachable을 그대로 재사용),
	// StartLocation에서 실제로 도달 가능한 것을 찾는다.
	// 버그 수정(사용자 지시) — FindPathFromNearestReachable과 대칭으로, 가장 가까운 마커측 후보(Inbound
	// 우선)가 점유 경합으로만 막혀 있으면 더 먼 후보로 갈아타지 않고 기다린다.
	// FixedStartWaypoint는 위 함수와 같은 의미로 그대로 전달된다(그래프 이동 중 재탐색 대응).
	bool FindPathToNearestMarkerWaypoint(const FVector& StartLocation, const FVector& MarkerLocation, AFactoryAgentBase* RequestingAgent, TArray<AFactoryNavWaypoint*>& OutRoute, AFactoryNavWaypoint* FixedStartWaypoint = nullptr) const;

	// 사용자 리포트(2026-08-07) — "앵커가 3000~4600유닛 떨어져 있다" 경고가 반복됐다. 원인 후보가 레벨의
	// ConnectedWaypoints 배선인데, 실패 로그에는 내부 오브젝트 이름만 찍혀서 에디터에서 어느 노드인지
	// 찾을 수가 없었다. 그래프를 유향 그래프로 보고 강한 연결 요소를 구해, 제 역할을 못 하는 노드를
	// 좌표·Access와 함께 출력한다(판정 기준이 되는 배선 규약은 구현부 주석 참고 — Outbound=소스,
	// Inbound=싱크라서 "메인 격자와 양방향으로 오갈 수 있는가"로 재면 정상 노드가 전부 걸린다).
	// IsUsableBy 필터가 에이전트 타입마다 달라 결과도 달라지므로 타입별로 돌린다(아틀라스에겐 멀쩡한
	// 격자가 배송로봇에겐 끊겨 있을 수 있다).
	// OnWorldBeginPlay에서 아틀라스/배송로봇 각각 1회 자동 실행되고, 콘솔 명령 `Atlas.Nav.AuditGraph`로
	// 배선을 고친 뒤 다시 확인할 수 있다.
	void AuditGraphConnectivity(EActorType AgentType) const;

protected:
	virtual void OnWorldBeginPlay(UWorld& InWorld) override;

private:
	UPROPERTY()
	TArray<TObjectPtr<AFactoryNavWaypoint>> AllWaypoints;

	// 버그 수정(사용자 리포트, 2026-07-30) — 턴 페널티를 "지금 밟는 간선 길이 × 비율"로 계산하던 방식은
	// 간선 길이가 균일하다는 전제에서만 맞았다. 실제 레벨은 425개 노드에 간선 길이가 제각각이라, 같은
	// "턴 1회"가 진입 간선 길이에 따라 몇 배씩 차이 났고 그 결과 **턴을 더 많이 하는 경로가 더 싸지는**
	// 역전이 생겼다(거리가 같을 때 400유닛 간선으로 1번 꺾기 = 600 vs 100유닛 간선으로 3번 꺾기 = 450).
	// 이제 턴 1회 비용을 그래프 전체 평균 간선 길이 기준의 상수로 고정한다 — 어느 턴이든 같은 값이라
	// "방향 전환 횟수 최소화"라는 원래 의도를 정직하게 표현하고, 레벨 스케일에 자동으로 맞춰져
	// WaypointTurnPenaltyRatio(기존 Balance 값)를 그대로 재사용할 수 있다.
	// OnWorldBeginPlay에서 1회 계산.
	float AverageEdgeLength = 0.f;

	// 성능 수정(사용자 확인, 2026-08-07) — 레벨의 배선 규약상 Outbound는 들어오는 간선이 없고(소스)
	// Inbound는 나가는 간선이 없다(싱크). 그런데 아래 두 함수의 후보 루프는 그런 노드까지 시작점/목표로
	// 넣고 다익스트라를 끝까지 돌린 뒤 실패했다 — 성공할 수 없는 게 확정된 후보에 매번 전체 탐색을 낭비한
	// 것이고(두 루프가 중첩되면 후보 수의 제곱), 실측 로그가 한 번의 경로 요청에 수백 줄씩 쏟아진 원인이다.
	// 나가는 간선이 0이면 시작점이 될 수 없고(Start==Target 경우는 후보 루프 이전에 따로 처리된다),
	// 들어오는 간선이 0이면 목표가 될 수 없다 — 결과를 바꾸지 않는 순수 가지치기다.
	// AccessFlags가 아니라 실제 간선 수로 판정한다(레벨이 규약을 어겨도 안전하고, 규약 위반 자체는
	// AuditGraphConnectivity가 따로 신고한다). IsUsableBy 필터를 적용하지 않은 보수적 판정이라
	// "간선이 있는데 이 타입은 못 쓰는" 노드는 걸러지지 않고 남는다 — 덜 거를 뿐 오작동은 없다.
	UPROPERTY()
	TSet<TObjectPtr<AFactoryNavWaypoint>> NodesWithoutOutgoingEdges;

	UPROPERTY()
	TSet<TObjectPtr<AFactoryNavWaypoint>> NodesWithoutIncomingEdges;
};
