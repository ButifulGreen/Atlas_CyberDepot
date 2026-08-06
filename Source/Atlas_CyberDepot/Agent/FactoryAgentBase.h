// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Character.h"
#include "Components/SceneComponent.h"
#include "EventBus/FactoryEventTypes.h"
#include "FactoryAgentBase.generated.h"

class URepairProgressComponent;
class AIdleWaitingZone;
class AFactoryNavWaypoint;
class UFactoryWaypointNavigationSubsystem;

// Docs/08_Navigation.md — 그래프 경유 중 어느 구간인지 구분(Blueprint/리플리케이션 불필요라 순수 C++ enum).
enum class EWaypointTravelPhase : uint8
{
	None,
	TraversingGraph,
	FinalHop,
};

// Docs/08_Navigation.md — 안전거리 라인트레이스 시작점+방향 마커. UStorageSlotMarkerComponent와 동일한
// 패턴으로 뷰포트에서 위치/회전을 직접 드래그해 배치한다(컴포넌트의 전방 벡터 = 트레이스 방향).
// 로봇 블루프린트마다 원하는 개수만큼 자유롭게 추가·배치할 수 있다.
UCLASS(ClassGroup = (Agent), meta = (BlueprintSpawnableComponent))
class USafetyTraceMarkerComponent : public USceneComponent
{
	GENERATED_BODY()
};

// Docs/04_Agent_AI.md §4 — 아틀라스/운송로봇/NPC 공용 베이스. 2단계(스켈레톤) 대상.
UCLASS()
class AFactoryAgentBase : public ACharacter
{
	GENERATED_BODY()

public:
	AFactoryAgentBase();

	// CLAUDE.md 5번 규칙 준수(v1.0.0 정리, 2026-07-30) — 플레이테스트로 조정될 값인데 static constexpr로
	// 하드코딩돼 있어 재컴파일 없이는 못 바꿨다(FactoryTransportRobot의 MaxBreakdownChanceCap과 동일한 사례).
	// "Moving/Pause인데 이 시간 넘게 실제로 안 움직이면 막힌 것으로 간주"하는 안전망 임계치.
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|WaypointNav")
	float BlockedThresholdSeconds = 2.f;

	// Docs에 없는 구현값 — 캡슐 위에 DisplayName/OperationCount를 띄우는 디버그 라벨(0.1초 주기 타이머).
	// v1.0.0 정리(2026-07-30) — 끄는 스위치가 아예 없어 로봇 수만큼 타이머가 상시 돌았다. 기본값은 true라
	// 지금까지의 화면 그대로이고, 패키징/시연 전에 여기서 끄면 타이머 자체가 등록되지 않는다.
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|Debug")
	bool bShowOperationCountDebugLabel = true;

	UPROPERTY(Replicated, BlueprintReadOnly)
	FGuid AgentID;

	// 사용자 지시 — 아웃라이너에 보이는 이름(GetActorLabel)과 로그에 찍히는 이름(GetName, 런타임 스폰 시
	// 자동 생성되는 내부 UObject 이름)이 서로 달라 특정 로봇을 찾기 어렵다는 문제 해결용. 서버가
	// BeginPlay에서 AMSmartFactoryManager::AllocateNextAgentDisplayNumber로 타입별 일련번호를 받아 한 번만
	// 채우고("Atlas-03" 형태), 이후 모든 로그는 GetName() 대신 이 값을 쓴다. OnRep_DisplayName에서
	// SetActorLabel도 같이 호출해 아웃라이너 표시도 통일한다.
	UPROPERTY(ReplicatedUsing = OnRep_DisplayName, BlueprintReadOnly)
	FString DisplayName;

	// Docs/01_EventBus_DataPipeline.md의 EActorType과 04_Agent_AI.md의 EAgentType이 동일한 값 구성이라 하나로 통합
	UPROPERTY(EditDefaultsOnly, BlueprintReadOnly)
	EActorType AgentType = EActorType::AtlasRobot;

	// 디버깅 편의 — VisibleAnywhere 없이 BlueprintReadOnly만으로는 디테일 패널에 안 뜬다.
	UPROPERTY(VisibleAnywhere, ReplicatedUsing = OnRep_CurrentState, BlueprintReadOnly)
	EAgentState CurrentState = EAgentState::Idle;

	UPROPERTY(BlueprintReadOnly)
	float BlockedTimer = 0.f;

	// Docs/10_Benchmark_Replay.md — 리플레이용 FStateSnapshot 발행 주기(이동 중일 때만 적용, 정지 상태는
	// OnRep_CurrentState의 즉시 발행으로 충분해 주기 샘플링 대상에서 뺀다). 서버/클라이언트 각자 권한과
	// 무관하게 자기가 보는 값을 독립적으로 발행한다(리슨 서버 멀티플레이에서 각 플레이어가 리플레이를
	// 각자 로컬로 볼 수 있어야 한다는 설계).
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|Replay")
	float ReplaySnapshotIntervalSeconds = 0.1f;

	// 버그 수정(사용자 요청, 대비책) — 그래프 구간/FinalHop 안전 트레이스 둘 다 AFactoryAgentBase 파생
	// 액터만 감지 대상이라, 선반 같은 정적 지오메트리에 막히면 Pause조차 안 걸리고 영구 정지할 수 있다
	// (원인 특정 전 최후의 안전망 — Tick 참고). CurrentState==Moving인데 BlockedThresholdSeconds 넘게
	// 안 움직이면 이 간격으로 원인을 가리지 않고 강제 재탐색을 반복 시도한다.
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|WaypointNav")
	float BlockedRecoveryRetryIntervalSeconds = 2.f;

	// (2026-08-06) 한때 최종 홉 동안 DetourCrowd 스티어링을 끄는 옵션을 뒀었다. "1cm 정밀 도착이 회피 밀림
	// 때문에 수렴하지 못한다"는 가설이었으나, 실제 원인은 선반 작업 거리가 짧아 작업 지점이 물리적으로
	// 도달 불가능했던 것이었다(거리를 80으로 늘리자 해소). 회피를 끄면 우회조차 못 해 증상이 즉시
	// 악화되기만 했으므로 옵션째 제거했다 — 아래 MaxFinalHopRerouteAttempts와 인프라의 시작 시
	// 도달 가능성 검증이 그 자리를 대신한다.

	// 버그 수정(사용자 리포트, 2026-08-06) — 최종 홉이 물리적으로 막히면 BlockedTimer 안전망이
	// AbandonWaypointRouteAndReroute를 부르는데, FinalHop 재탐색은 "이미 목표 웨이포인트 위"로 판정돼
	// 같은 좌표로 같은 이동을 다시 걸 뿐이다(실측 72초 동안 무한 반복, 그 사이 엔진 블록 감지 카운터까지
	// 매번 리셋돼 실패로 승격되지도 못했다). 이 횟수를 넘기면 재탐색을 포기하고 이동 실패로 승격시켜
	// 배정을 반납·재큐잉한다.
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|WaypointNav", meta = (ClampMin = "1"))
	int32 MaxFinalHopRerouteAttempts = 3;

	// Docs/04_Agent_AI.md IsEligibleForQuickCheck()이 참조하지만 어디에도 멤버로 정의돼 있지 않아
	// 5단계에서 추가 — AIdleWaitingZone::TryReserveSlot/ReleaseSlot이 갱신한다.
	UPROPERTY(BlueprintReadOnly)
	bool bIsParkedInIdleZone = false;

	// 7단계 후속 — 선입선출 없이 실행 시 1회만 고정 배정되는 홈 대기실/슬롯. UOutboundDispatchSubsystem::
	// AssignHomeIdleZoneSlots가 레벨 시작 시 채운 뒤로는 세션 내내 그대로 유지된다(리플리케이트 안 함 —
	// CurrentAssignment와 동일하게 서버 전용 부기 값).
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly)
	TWeakObjectPtr<AIdleWaitingZone> HomeIdleZone;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly)
	int32 HomeSlotIndex = -1;

	// 대기실로 향해 이동하는 동안만 true(도착하면 즉시 false로 내려감). bIsParkedInIdleZone("지금 앉아있음")과
	// 달리 "지금 그리로 가는 중"만을 뜻해, OnArrivedAtDestination이 이 도착이 대기실행인지 판별하는 용도.
	UPROPERTY(BlueprintReadOnly)
	bool bIsHeadingToIdleZone = false;

	virtual void SetState(EAgentState NewState);
	FStateSnapshot ToSnapshot() const;

	// 사용자 지시(2026-07-30) — UTrainingDataRecorderSubsystem이 태스크 생명주기 이벤트를 받았을 때, 그
	// 이벤트만으로는 알 수 없는 에이전트 전체 상태(위치/상태/소지품/누적작업수)를 같은 줄에 함께 싣기
	// 위해 public으로 노출한다. 순수 조회라 외부 호출이 안전하다.
	FTrainingLogEntry BuildTrainingLogEntry() const;

	// 7단계 후속 — AIdleWaitingZone::AssignHomeSlots가 호출해 HomeIdleZone/HomeSlotIndex를 채운다.
	void AssignHomeIdleZoneSlot(AIdleWaitingZone* Zone, int32 SlotIndex);
	// 7단계 신규 — 유휴 상태(할 일 없음)면 항상 대기실로 향한다는 규칙의 공용 구현.
	// Atlas/TransportRobot 양쪽에서 동일하게 쓰여 베이스에 한 번만 둔다. 자신의 고정 홈 슬롯으로만 이동하므로
	// 검색/경합이 없다 — 이미 향하는 중이거나 파킹돼 있으면 즉시 true, 홈이 배정 안 됐으면 false.
	bool TryHeadToIdleZone();
	// OnArrivedAtDestination 맨 앞에서 호출 — 대기실로 향하던 중이었으면 Idle로 전환하고 true(호출부는 이후 로직을 건너뛴다).
	bool TryHandleIdleZoneArrival();
	// 파킹 중이던 로봇이 새 작업을 받을 때(AcceptStationAssignment/AcceptTransportTask 맨 앞) 호출. 파킹 중이 아니면 no-op.
	void LeaveIdleZoneIfParked();

	// Docs/08_Navigation.md — 웨이포인트 그래프를 경유해 TargetWaypoint까지 이동한 뒤, 그래프를 벗어나
	// FinalHopTarget까지 짧게 직진 이동한다. Atlas/TransportRobot 양쪽이 목적지(선반/트레이/대기실)
	// 진입 시 공용으로 쓴다. 버그 수정 — TargetWaypoint를 nullptr로 넘기면, 슬롯/트레이마다 사람이 미리
	// 지정해둔 고정 도킹 참조 대신 FinalHopTarget(마커 좌표)에 가장 가깝고 실제로 도달 가능한 웨이포인트를
	// 매번 동적으로 찾는다(호출부가 구체적인 도킹 웨이포인트를 알고 있을 때만 명시적으로 넘기면 됨).
	bool TryRequestWaypointRoute(AFactoryNavWaypoint* TargetWaypoint, const FVector& FinalHopTarget);

	// 버그 수정 — 경로 탐색/첫 홉 예약이 경합으로 실패해도 재시도가 전혀 없어 로봇이 영구 정지하는 문제가
	// 있었다. 이 간격으로 같은 요청(TargetWaypoint/FinalHopTarget)을 자동 재시도한다.
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|WaypointNav")
	float WaypointRetryIntervalSeconds = 1.f;

	// 버그 수정(사용자 리포트, 2026-08-07 — 배송로봇 5대 교착) — 다음 홉 예약 실패 시의 재시도가 타임아웃
	// 없이 무한 반복이었고, Tick의 정지 감지 안전망마저 bIsWaitingForNextHopReservation을 명시적으로
	// 제외해서 어떤 복구 경로도 걸리지 않았다. A가 M을 쥔 채 N을 기다리고 B가 N을 쥔 채 M을 기다리는
	// 순환 대기가 성립하면 영구 교착이다(룩어헤드로 로봇마다 노드를 2개 이상 쥐고 있어 성립하기 쉽다).
	// 이 시간을 넘기면 같은 노드를 고집하지 않고 경로 전체를 다시 짠다.
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|WaypointNav", meta = (ClampMin = "1.0"))
	float NextHopWaitTimeoutSeconds = 8.f;

	// 순환 대기 양보 재시도 간격. 양보는 "우회 경로를 다시 짠다"는 뜻인데, 우회로가 구조적으로 아예 없는
	// 구간(외길)에서는 재탐색해도 같은 경로가 나와 매 초 양보만 반복하게 된다. 이 간격 안에는 다시 양보하지
	// 않고 NextHopWaitTimeoutSeconds 타임아웃에 맡긴다.
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|WaypointNav", meta = (ClampMin = "0.1"))
	float DeadlockYieldCooldownSeconds = 5.f;

	// 버그 수정(사용자 리포트, 2026-08-07 3차) — 경로의 Route[0]은 "지금 서 있는 자리" 앵커라는 전제로
	// 늘 인덱스 1부터 이동했다. 그런데 마커/대기실에서 출발할 때는 FixedStartWaypoint가 없어 위치 기준
	// 후보 탐색(Outbound 우선 정렬)이 앵커를 고르고, 그게 로봇의 실제 최근접 노드가 아닐 수 있다
	// (실측: Atlas-01/Atlas-07이 Atlas-03이 점유 중인 노드를 앵커로 잡음). 그 상태로 인덱스 1부터
	// 이동하면 실제 위치에서 Route[1]까지 격자를 대각선으로 가로지른다.
	// 이 반경 안에 있을 때만 "앵커 위에 서 있다"로 보고 건너뛰고, 그 밖이면 Route[0]도 밟아야 할 홉으로
	// 취급한다. 격자 최소 간격(실측 100)보다 작게 잡아야 옆 노드를 앵커로 오인하지 않는다.
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|WaypointNav", meta = (ClampMin = "1.0"))
	float WaypointAnchorArrivalRadius = 60.f;

	// 버그 수정(사용자 리포트, 2026-08-07 4차) — FinalHop에서 목적지 코앞까지 갔는데 짝 로봇/작업 대기로
	// 막힌 경우까지 BlockedTimer 안전망이 전체 경로를 버리게 두면, 마커를 떠나 한 바퀴 돌고 돌아오는
	// 큰 낭비가 생긴다(실측: Transport-10이 Atlas-04를 기다리다 9홉 우회를 2회 반복). 최종 지점까지
	// 이 거리 이내면 강제 재탐색을 보류하고 기다린다 — 그 대기는 짝이 작업을 시작하면 자연히 풀리고,
	// 진짜 도달 불가는 FinalHop 트레이스/MaxFinalHopRerouteAttempts가 따로 잡는다.
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|WaypointNav", meta = (ClampMin = "0.0"))
	float FinalHopBlockedRerouteMinDistance = 200.f;

	// 사용자 리포트(2026-08-07 5차) 진단용 — 후보 루프가 가까운 시작점을 제치고 먼 노드를 앵커로 잡았을 때
	// Warning을 남긴다. 그건 "가까운 후보들에서 목표까지 경로가 없어 루프가 밀렸다" = 그 방향으로 그래프가
	// 끊겨 있다는 신호다(실측: 남쪽 입고 구역에서 북쪽 출고 구역으로 가는 연결이 없어 모든 아틀라스가
	// 3900유닛 떨어진 노드를 앵커로 잡고 격자를 무시하고 직행).
	// 버그 수정(사용자 지적, 2026-08-07 6차) — 처음엔 판정을 **앵커까지의 절대 거리**로 했는데 오탐이었다.
	// 아틀라스 작업구역은 §8-A대로 자유 이동 영역이라 그래프 노드가 없고, 선반 앞 작업마커에서 가장 가까운
	// 노드가 선반 양옆의 통합 웨이포인트(Common+In+Out, 아틀라스 전용)라 500~650유닛이 **정상**이다.
	// 배선을 다 고친 뒤에도 이 경고가 계속 떠서, 진짜 이상을 덮는 소음이 됐다.
	// "앵커가 멀다"와 "가까운 후보가 실패해서 밀렸다"는 다른 사건이다 — 최근접 시작 후보
	// (UFactoryWaypointNavigationSubsystem::FindNearestStartCandidate)를 제치고 뽑혔는지로 판정하고,
	// 이 값은 그 둘의 거리 차 허용치로 쓴다(같은 거리대 안에서 방향 tier로 갈리는 정상 케이스를 봐주려고
	// 0이 아닌 여유를 둔다).
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|WaypointNav", meta = (ClampMin = "0.0"))
	float WaypointAnchorFallbackWarningDistance = 300.f;

	// 순환 대기 탐지용 — 다음 홉 예약을 기다리는 중이면 그 노드, 아니면 nullptr.
	AFactoryNavWaypoint* GetAwaitedWaypoint() const;

	// FindPath의 점유 페널티가 "이 노드가 곧 비워질지"를 묻는 데 쓴다. 지나가는 중인 로봇이 점유한
	// 노드는 잠깐만 기다리면 되지만, 여기 해당하는 상태는 스스로 풀릴 기약이 없어 훨씬 큰 비용을
	// 매겨 우회를 유도해야 한다(AMSmartFactoryManager::WaypointStalledOccupiedPenaltyRatio).
	bool IsStalledOnGraph() const;

	// 길 터주기(TryStepAsideFromNode)가 "비켜설 후보가 상대의 진행 경로 위인지" 판단하는 데 쓴다.
	// 아직 지나지 않은 구간(지금 쥔 노드부터 끝까지)만 본다.
	bool IsWaypointOnRemainingRoute(const AFactoryNavWaypoint* Waypoint) const;

	// 버그 수정 — 웨이포인트 경로를 따라 이동 중(TravelPhase==TraversingGraph)일 때 새 이동/배정 요청이
	// 끼어들면, 그 시점에 예약해 쥐고 있던 노드를 반납하지 않고 그냥 내부 상태를 덮어써서 그 노드가
	// 영구히 "점유됨"으로 남아 그 노드를 지나야 하는 모든 다른 로봇의 경로 탐색이 막히는 광범위한
	// 그리드락으로 번졌다. TryRequestWaypointRoute 진입 시, 그리고 AcceptStationAssignment/
	// AcceptTransportTask처럼 완전히 새로운 의도로 전환되는 지점에서 호출해 먼저 정리한다.
	void AbandonAnyActiveWaypointRoute();

	// OnArrivedAtDestination 맨 앞에서(TryHandleIdleZoneArrival보다도 먼저) 호출.
	// 경로 중간/최종 홉 이동 중이면 다음 단계를 알아서 진행하고 true 반환(호출부는 아무것도 안 함).
	// 웨이포인트 경로가 아예 없었거나 최종 홉까지 전부 끝났으면 false — 호출부가 평소처럼 처리.
	bool TryHandleWaypointRouteArrival();
	// 안전거리 감지가 전방에서 고장 로봇을 발견했을 때 호출. 현재 홉 예약을 반납하고
	// 현재 위치 기준으로 같은 최종 목적지를 다시 탐색한다(막힌 노드는 점유 중이라 자동 제외됨).
	void AbandonWaypointRouteAndReroute();

	// Docs/08_Navigation.md — 안전거리 감지. 배치된 USafetyTraceMarkerComponent 각각의 위치/전방
	// 벡터를 시작점/방향으로 써서 라인트레이스한다. 예약이 항상 완벽하지 않은 현실을 반영하는
	// 반응형 안전망 레이어. 마커를 하나도 안 배치했으면(과도기) 정면 1방향으로 대체한다.
	// 사용자 리포트(2026-08-07) — 1.0초는 폴링이 너무 성겼다. 정면 접근이면 두 로봇의 상대속도로 초당
	// 수백 유닛이 줄어드는데 SafeDistanceUnits가 300이라, "아무것도 없음"과 "이미 충돌" 사이에 검사가
	// 한 번도 안 들어가는 구간이 생긴다. 트레이스는 에이전트당 마커 수만큼이라 이 주기로도 충분히 싸다.
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|Safety")
	float SafetyTraceIntervalSeconds = 0.15f;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|Safety")
	float SafeDistanceUnits = 300.f;

	// 사용자 리포트(2026-08-07) — 예전엔 두께 없는 라인트레이스라 옆으로 조금만 어긋난 상대를 그대로
	// 관통했다. 이 반경의 구체를 쓸어(sweep) 로봇 폭을 반영한다. 0으로 두면 예전 라인트레이스 동작.
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|Safety", meta = (ClampMin = "0.0"))
	float SafetyTraceRadius = 40.f;

	// 사용자 지시(2026-08-07) — 세이프티는 초당 여러 번 도는 상시 로직이라 로그를 켜두면 다른 로그가
	// 전부 묻힌다. 기본값 false로 출력에서 제외하고, 세이프티 자체를 파고들 때만 켠다
	// (프로젝트 로깅 규율의 "조용한 return 금지"에 대한 사용자 승인 예외 — 분기 자체는 그대로 남기고
	// 출력만 게이팅한다).
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|Debug")
	bool bLogSafetyTrace = false;

	// 사용자 요청(2026-08-07) — 트레이스 라인의 길이/위치를 눈으로 확인하기 위한 시각화. 매 검사마다
	// 마커별로 시작점에서 SafeDistanceUnits만큼 선을 긋고(미탐지 초록/탐지 빨강), 탐지 시 히트 지점에
	// 구체를 찍는다. 로그와 달리 화면만 차지하므로 별도 스위치로 둔다.
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|Debug")
	bool bShowSafetyTraceDebug = false;

	// 버그 수정(사용자 지시, 회피 재설계) — 예전엔 상대가 Working/Idle(의도된 정지)이면 회피를 전적으로
	// 엔진 Detour Crowd(RVO)에 위임했는데, RVO는 국소 반응형이라 좁은 틈에서 로컬 미니멈(제자리 흔들림)에
	// 빠질 수 있었다(실제 재현). 이제 그래프 구간은 감지 즉시 판단한다 — Broken이거나 나와 다른
	// EActorType이면서 Moving이면 AbandonWaypointRouteAndReroute로 즉시 재탐색, 그 외(같은 타입은 상대
	// 상태 무관, 다른 타입이라도 정지 상태)는 EAgentState::Pause로 전환해 대기+재확인한다. 후진/우회
	// 지점 탐색처럼 새 이동을 만들어내지 않는다 — 새 이동은 그 자체로 또 다른 실패 지점이었다.
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|Safety")
	float PauseRerouteTimeoutSeconds = 5.f;

	// FinalHop(그래프를 벗어난 마지막 접근) 전용 면(박스) 트레이스 — 정지 로봇과 선반 사이처럼 좁은
	// 구간은 그래프 예약 확장(웨이포인트)만으로 전부 커버되지 않아 별도 판정을 둔다. FinalHop 진입 중
	// (아직 도착 전)에만 동작하고, 감지되면 Pause, 없어지면 재개, 도착하면 동작을 멈춘다 — 이 판정은
	// 진입하는 로봇에만 적용되고 이미 작업을 마치고 벗어나는 로봇(그래프 구간으로 전환됨)은 적용받지
	// 않는다. 그래프 구간과 달리 이 짧은 구간은 접근 각도를 바꿀 여지가 거의 없어 새 목적지 탐색 대신
	// 정지 후 재확인만 한다.
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|Safety")
	float FinalHopTraceDistance = 250.f;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|Safety")
	float FinalHopTraceHalfWidth = 80.f;

	// 버그 수정 — 안전거리/FinalHop 트레이스 둘 다 "이번 트립에서 나와 핸드오프할 상대"까지 장애물로
	// 감지하면, 정작 만나야 할 상대를 스스로 감지해 접근을 멈춰버린다. 아틀라스/배송로봇이 각자 자기
	// 트립의 짝을 반환하도록 override해서 트레이스 대상에서 제외한다.
	virtual AFactoryAgentBase* GetCurrentTripPartner() const { return nullptr; }

	// 버그 수정(사용자 리포트, 2026-08-05) — 안전 트레이스에서 제외할 상대. 기본은 트립 파트너와 같지만,
	// 배송로봇은 트립 ID 조회가 일시적으로 빗나가는 구간이 있어 목적지 작업존 점유자까지 포함하도록
	// override한다. "핸드오프 게이팅용 짝"(GetCurrentTripPartner)과 "장애물로 보면 안 되는 상대"는
	// 서로 다른 판정이라 의도적으로 분리했다 — 게이팅 쪽 의미를 건드리면 Waitbound 통과 조건이 바뀐다.
	virtual AFactoryAgentBase* GetTraceExemptAgent() const { return GetCurrentTripPartner(); }

	// 버그 수정(사용자 지시) — FinalHop 트레이스가 Broken 상대를 감지했을 때 기본은 Pause(수리 끝날 때까지
	// 대기)지만, 선반은 칸이 여러 개라 정비 중인 NPC가 접근을 막는 경우 다른 칸으로 재할당하는 게 더
	// 합리적이다(선반 접근 시에만 해당 — 트레이는 대안이 없어 기본 Pause가 맞다). 아틀라스가 override해
	// 처리하고, 실제로 재할당했으면 true(호출부는 기본 Pause를 건너뛴다). 기본 구현은 처리 안 함(false).
	virtual bool TryHandleFinalHopBrokenBlock(AFactoryAgentBase* BrokenAgent) { return false; }

	// 버그 수정(사용자 지시, Waitbound) — 그래프 마지막 노드가 EWaypointAccess::Waitbound면 도착해도
	// 곧장 FinalHop으로 넘어가지 않고 이 훅이 true를 반환할 때까지 예약을 쥔 채 대기한다(그동안
	// WaitboundRecheckIntervalSeconds 간격으로 재확인). 기본은 항상 통과(게이팅 없음) — 배송로봇만
	// override해서 짝 아틀라스가 자기 마커에 먼저 도착(Working)했는지 확인한다(선반 마커가 깊이축으로만
	// 떨어져 있어 배송로봇이 먼저 진입하면 뒤따르는 아틀라스가 물리적으로 가로막히는 문제의 해결책).
	virtual bool CanProceedFromWaitbound() const { return true; }

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|WaypointNav")
	float WaitboundRecheckIntervalSeconds = 1.f;

	// 사용자 지시(2026-07-26) — 지금 이동 중인 홉 하나만 예약하면 매 홉 도착마다 "도착→다음 홉 예약→
	// 재이동" 사이클이 돌아 정지-재가속처럼 보인다. 이 값(현재 홉 포함, 1~5)만큼 앞서 미리 예약을
	// 확보해두면 TryEarlyAdvanceGraphHop이 이미 확보된 홉으로 감속 완료 전에 넘어갈 수 있어 완전정지 없이
	// 지나간다. 값을 키우면 다른 로봇이 그만큼 더 많은 노드를 우회해야 해서 경로의 방향전환 횟수가
	// 늘어날 수 있다 — 사용자 지시로 이 상충관계 자체를 혼잡 데이터로 의도적으로 노출한다(Balance로 조정).
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|WaypointNav", meta = (ClampMin = "1", ClampMax = "5"))
	int32 WaypointLookaheadHopCount = 2;

	// 목표 홉까지 이 거리 이내로 들어오고 다음 홉이 이미 예약(위 룩어헤드)돼 있으면, 완전히 도착(감속
	// 종료)하기 전에 다음 홉으로 이동 명령을 먼저 넘긴다. 그래프 마지막 노드로의 전환(Waitbound 게이팅과
	// 얽혀있어 반드시 실제 도착 시점에 처리해야 함)에는 적용하지 않는다.
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|WaypointNav")
	float WaypointEarlyAdvanceDistance = 150.f;

	// 버그 수정(사용자 지시) — 배송로봇 전용(override로 true). 새 이동 목적지 방향이 현재 정면과 크게
	// 다르면, 그래프 홉/FinalHop 이동을 바로 시작하지 않고 먼저 제자리에서 목표 각도까지 회전을 마친 뒤
	// 스스로 이동을 재요청한다(무한궤도 느낌). 기본은 false — 대부분의 에이전트는 기존처럼 즉시 이동.
	virtual bool ShouldTurnInPlaceBeforeMoving() const { return false; }
	virtual float GetTurnInPlaceAngleThresholdDegrees() const { return 15.f; }
	virtual float GetTurnInPlaceAngularSpeedDegrees() const { return 180.f; }

	// 사용자 리포트(2026-08-06) — 제자리 회전은 Tick이 액터 Yaw만 보간해 돌리므로 CharacterMovement의
	// 속도가 0이다. ABP 로코모션이 GetVelocity()만 보면 그 동안 Idle이 재생돼, 다리가 달린 휴머노이드가
	// "회전하는 원판에 선 채로" 도는 것처럼 보인다. 회전 사실과 그때 쓸 가상 이동 속도를 ABP에 노출한다.
	UFUNCTION(BlueprintPure, Category = "Animation")
	bool IsTurningInPlace() const { return bIsTurningInPlace; }

	// 부호 있는 각속도(deg/s, 양수=오른쪽으로 회전). 회전 중이 아니면 0 — ABP가 좌/우 회전 애니메이션을
	// 나눠 쓸 때 사용한다(지금 한 종류만 쓴다면 무시해도 된다).
	UFUNCTION(BlueprintPure, Category = "Animation")
	float GetTurnInPlaceYawRate() const;

	// ABP의 로코모션 블렌드스페이스 Speed 축에 GetVelocity() 대신 물리는 값. 실제로 이동 중이면 수평 속도
	// 그대로, 제자리 회전 중이면 TurnInPlaceLocomotionSpeed, 둘 다 아니면 0.
	UFUNCTION(BlueprintPure, Category = "Animation")
	float GetLocomotionSpeed() const;

	// Direction 축용. 제자리 회전 중이면 회전 방향 부호를 붙인 TurnInPlaceStrafeDirection, 아니면 0.
	// ABP가 기존 CalculateDirection 결과 대신 이 값을 쓰도록 IsTurningInPlace()로 분기한다.
	// CalculateDirection은 속도가 0이면 계산 없이 0을 반환하므로(UKismetAnimationLibrary), 회전 중에는
	// 기존 경로가 항상 0으로 죽는다 — 그래서 대체값이 필요하다.
	UFUNCTION(BlueprintPure, Category = "Animation")
	float GetTurnInPlaceDirection() const;

	// 제자리 회전 중 ABP에 보고할 가상 이동 속도. 블렌드스페이스에서 걷기 구간에 들어가는 값이어야 하며,
	// 발이 미끄러져 보이지 않는 지점을 실기에서 맞춰야 한다(회전 각속도와 보폭의 관계라 정답이 없다).
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|Animation", meta = (ClampMin = "0.0"))
	float TurnInPlaceLocomotionSpeed = 100.f;

	// 제자리 회전 중 Direction 축에 물릴 크기(부호는 회전 방향이 결정). 0이면 제자리 전진 걷기,
	// 90이면 완전한 옆걸음. 기본 45는 ABP가 이미 OrientRotationToMovement 경로에서 쓰고 있는 클램프
	// 범위(±45)와 같은 값 — 블렌드스페이스가 확실히 커버하는 구간이라 여기서 출발한다.
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Balance|Animation", meta = (ClampMin = "-180.0", ClampMax = "180.0"))
	float TurnInPlaceStrafeDirection = 45.f;

	// AFactoryAIController::RequestMoveWithFilter 맨 앞에서 호출. ShouldTurnInPlaceBeforeMoving()이
	// false거나 각도 차이가 임계값 이하면 즉시 false 반환(호출부가 평소처럼 MoveTo 진행). 회전이
	// 필요하면 상태만 세팅하고 true 반환(호출부는 지금 MoveTo를 걸지 않는다) — 회전이 끝나면 Tick이
	// 알아서 AIController->RequestMoveWithFilter를 다시 호출한다.
	// bPreciseArrival은 회전이 끝난 뒤 이동을 재요청할 때 원래 요청과 같은 도착 정밀도를 쓰기 위해 보관만 한다.
	bool TryBeginTurnInPlaceBeforeMoving(const FVector& Destination, class AFactoryAIController* AIController, bool bPreciseArrival);

	// 버그 수정(사용자 지시) — 도착 후 특정 방향(Yaw)을 바라보도록 부드럽게 회전만 한다(후속 이동
	// 없음). 위 TryBeginTurnInPlaceBeforeMoving과 같은 보간 메커니즘을 재사용하되, 완료 시 이동
	// 요청을 하지 않는다는 점만 다르다 — 배송로봇이 작업마커 도착 직후 마커의 설정 방향으로 정렬할 때 사용.
	void BeginTurnInPlaceToFaceRotation(float TargetYaw);

	// 사용자 지시(2026-08-05) — 작업 지점에 도착한 뒤 작업 마커를 바라보게 하는 데 쓴다. 마커에 저장된
	// 회전값이 아니라 "현재 위치에서 그 지점을 향하는" 각도를 계산하므로, 작업 거리를 바꿔도 항상 마커를
	// 정면으로 본다. Pitch/Roll은 배제하고 Yaw만 반환.
	float ComputeYawToFaceLocation(const FVector& TargetLocation) const;

	// AFactoryAIController::OnMoveCompleted가 이동 성공 시 호출. 아틀라스/운송로봇이 override해
	// 도착 후 행동(TransferItem 등)을 트리거한다. 6단계 오케스트레이션 레이어에서 신규 추가.
	virtual void OnArrivedAtDestination() {}

	// 사용자 리포트(2026-08-05) — 그랩이 엉뚱한 위치에서 트리거되는 원인을 좁히려면 그 순간 그래프 이동이
	// 어느 단계였는지가 필요하다. 읽기 전용 접근자(파생 클래스의 상시 진단 로그가 참조 — 진단 코드 정리
	// 시 같이 지우면 EnsureAtWorkLocationOrReapproach가 깨진다).
	EWaypointTravelPhase GetTravelPhase() const { return TravelPhase; }

	// 사용자 지시(2026-08-05) — 제자리 회전이 목표 각도에 도달한 순간 Tick이 호출한다. 아틀라스가
	// override해 "대상을 바라본 뒤에" 미뤄둔 그랩 몽타주를 시작하는 데 쓴다. 이동 재요청이 걸린
	// 회전(TryBeginTurnInPlaceBeforeMoving)에서도 호출되지만, 보류된 작업이 없으면 아무 일도 안 한다.
	virtual void OnTurnInPlaceCompleted() {}

	// AFactoryAIController가 MaxMoveRetryAttempts를 전부 소진했을 때 호출(진짜 길찾기 불가 — 레벨
	// NavMesh/지오메트리 문제일 가능성이 높다). 베이스는 웨이포인트 경로 상태만 정리(점유 반납, 재시도
	// 타이머 취소)한다. Atlas/TransportRobot이 override해 자기 배정/트립까지 정리하고 Idle로 복귀한다.
	virtual void OnMoveFailedPermanently();

	// CurrentState==Working인 동안 Tick에서 주기적으로 호출(파트너 대기 재시도 등). 6단계 신규.
	virtual void OnWorkingTick(float DeltaTime) {}

	virtual void Tick(float DeltaTime) override;

	// AtlasRobot/TransportRobot가 각자 OperationCount/MaintenanceThreshold로 구현(override)한다.
	// AIdleWaitingZone·AMSmartFactoryManager처럼 구체 타입을 모르는 코드가 공용으로 판정할 수 있도록
	// 6단계에서 베이스에 추가.
	virtual bool IsMaintenanceDue() const { return false; }
	virtual float GetOperationRatio() const { return 0.f; }
	// Docs에 없는 구현값 — AIdleWaitingZone의 배치 정비 디스패치 판정(BatchMaintenanceOperationThreshold)이
	// 절대값(예: 100) 기준으로 필요해 추가. AtlasRobot/TransportRobot이 override.
	virtual int32 GetOperationCount() const { return 0; }
	virtual void ApplyRestDecay(int32 Amount) {}

	// AI 학습 로그(FTrainingLogEntry, 사용자 지시 2026-07-23)용 — 아틀라스/배송로봇만 override한다.
	// NPC는 물류 아이템을 소지하지 않고 정식 배정 ID도 없어 베이스 기본값(false/Invalid Guid) 그대로 둔다.
	virtual bool TryGetCarriedItemType(EItemType& OutItemType) const { return false; }
	virtual FGuid GetCurrentAssignmentID() const { return FGuid(); }

	// URepairProgressComponent::OnRepairCompleted가 호출. 베이스 기본 구현은 배정/트립이 없는 에이전트용
	// (Idle 전환뿐). AtlasRobot/TransportRobot는 override해 CurrentAssignment/CurrentTask가 남아있으면
	// (자연 발생 고장은 항상 Working 도중 롤링되므로 보존돼 있음) Working으로 복귀시켜 기존 재시도 경로가
	// 이어받게 한다 — 00_DesignPrinciples.md의 "예약을 유지한 채 수리 후 재개" 원칙 실제 구현.
	virtual void ResumeAfterRepair() { SetState(EAgentState::Idle); }

	// AtlasRobot/TransportRobot가 자신의 RepairComponent를 반환하도록 override한다.
	// AFactoryNPCHuman::AssignMaintenance처럼 구체 타입을 모르는 코드가 접근할 수 있도록 6단계에 이어 추가.
	virtual URepairProgressComponent* GetRepairComponent() const { return nullptr; }

	// Docs에 없는 구현값 — 정비 사이클(NPC 접근+수리) 단독 테스트용 디버그 훅.
	// AtlasRobot/TransportRobot가 기존 EvaluateRotationOrContinue의 고장 처리 블록(TriggerBreakdown)을 그대로 재사용해 override한다.
	virtual void DebugForceBreakdown() {}

	virtual void GetLifetimeReplicatedProps(TArray<FLifetimeProperty>& OutLifetimeProps) const override;

protected:
	virtual void BeginPlay() override;
	// UOutboundDispatchSubsystem의 에이전트 레지스트리에서 자신을 해제한다(BeginPlay의 등록과 짝).
	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;

	UFUNCTION()
	virtual void OnRep_CurrentState();

	UFUNCTION()
	void OnRep_DisplayName();

private:
	// Docs에 없는 구현값 — 정비 임계치 테스트용 디버그 표시. GetRepairComponent()가 있는(=Atlas/TransportRobot)
	// 에이전트만 캡슐 중심 80유닛 위에 0.1초마다 GetOperationCount()+DisplayName을 갱신 표시한다(사용자
	// 지시 — 기존 1초 주기는 로봇이 이동하면 표시가 허공에 남았다가 새 위치에 다시 그려지는 것처럼 보였다).
	void DrawDebugOperationCountLabel();

	FTimerHandle DebugOperationCountTimerHandle;

	// Tick의 BlockedRecoveryRetryIntervalSeconds 판정용 — 마지막으로 강제 재탐색을 시도했던 시점의
	// BlockedTimer 값(BlockedTimer 자체는 계속 누적되므로, 이 값과의 차이로 다음 재시도 시점을 판단).
	float LastBlockedRecoveryAttemptSeconds = 0.f;

	// Tick의 ReplaySnapshotIntervalSeconds 판정용 누적 시간.
	float ReplaySnapshotAccumulatedSeconds = 0.f;

	// EventBus->PublishSnapshot(ToSnapshot())을 발행 — Tick(이동 중 주기)과 OnRep_CurrentState(상태 전환
	// 즉시)가 공용으로 호출.
	void PublishReplaySnapshot() const;

	// Docs/10_Benchmark_Replay.md — AI 학습 로그(FTrainingLogEntry) 공용 발행 경로. 기본형을 만드는
	// BuildTrainingLogEntry는 위 public 구역에 있고(외부 소비자 참고), 이동 관련 필드
	// (MoveDestination/SelectedWaypointName)까지 채우는 건 EmitMovementTrainingLog가 담당한다.
	void EmitTrainingLogEntry(const FTrainingLogEntry& Entry) const;
	// AIController->RequestMoveWithFilter를 호출하는 모든 지점에서 그 직전에 호출 — Waypoint가 nullptr이면
	// 마커 좌표(FinalHop)로 직행하는 이동이라는 뜻.
	void EmitMovementTrainingLog(const FVector& Destination, const AFactoryNavWaypoint* Waypoint) const;

	// 버그 수정(사용자 지시) — 그래프 중간 홉 예약이 경합으로 실패하면 예전엔 곧장 전체 재탐색을 했는데,
	// 그러면 지금 막힌 노드 하나 때문에 경로 전체를 다시 짜면서 엉뚱하게 먼 후보로 빠질 위험이 있었다
	// (실제 재현). 대신 원래 계획했던 같은 노드를 그대로 둔 채 이 자리에서 기다렸다가 같은 노드 예약만
	// 다시 시도한다 — 타임아웃 없이 무기한 대기(아래 플래그로 Tick의 BlockedTimer 안전망에서 제외).
	// 도착 직후 다음 홉 전환과 조기 전환(TryEarlyAdvanceGraphHop) 양쪽이 공유하는 단일 진입점 — 지금
	// 목표 홉(WaypointRouteIndex)이 이미 룩어헤드로 예약돼 있으면 곧장 이동, 아니면 예약을 시도한 뒤
	// 이동한다. 예전엔 이 역할과 "재시도" 역할이 RetryNextHopReservation으로 분리돼 있었는데 룩어헤드
	// 도입으로 "이미 예약돼 있는지 확인" 분기가 두 호출부 모두에 필요해져 하나로 합쳤다.
	void TryOccupyCurrentHopAndMove();
	FTimerHandle NextHopRetryTimerHandle;
	// WaypointReservedUpToIndex를 WaypointLookaheadHopCount가 허용하는 만큼 앞으로 계속 확장 시도한다
	// (비차단 — 실패해도 지금 이동 중인 홉은 이미 확보돼 있어 이동은 멈추지 않고, 다음 시도까지 대기).
	void TryExtendLookaheadReservations();
	FTimerHandle LookaheadReservationTimerHandle;
	// 목표 홉에 WaypointEarlyAdvanceDistance 이내로 접근했고 다음 홉이 이미 예약돼 있으면, 자연 도착
	// (감속 완료+콜백) 전에 다음 홉으로 넘어간다. Tick에서 매 프레임 호출(서버 권한, Moving 상태 한정).
	void TryEarlyAdvanceGraphHop();
	// 버그 수정(사용자 지시) — Tick의 BlockedTimer 안전망은 "왜 정지했는지" 모르는 채로 2초 넘게
	// 안 움직이면 무조건 전체 재탐색을 강제한다. 이 대기(같은 노드가 풀리길 기다리는 중)는 스스로
	// 무기한 재시도하는 정상 동작인데, 그 안전망이 끼어들면 지금 막힌 노드 대신 엉뚱한 노드로 튀는
	// 문제가 재발한다(혼잡한 구간에서 실제 재현) — 이 대기 중에는 안전망이 개입하지 않도록 제외시킨다.
	bool bIsWaitingForNextHopReservation = false;
	// 위 대기가 얼마나 이어졌는지(NextHopWaitTimeoutSeconds 판정용). 예약 성공/경로 정리 시 0으로 리셋.
	float NextHopWaitAccumulatedSeconds = 0.f;
	// FinalHop 코앞 대기 보류 로그를 정체 한 번당 한 줄로 제한하기 위한 플래그(실측: 한 로봇이 40줄 이상
	// 반복해 다른 로그를 덮었다). 다시 움직이기 시작하면 false로 돌아간다.
	bool bLoggedFinalHopBlockedWait = false;
	// 마지막으로 순환 대기 양보를 한 월드 시간. 양보가 곧 재탐색이라 경로 상태가 초기화되지만, 이 값은
	// 일부러 초기화하지 않는다 — 그래야 "재탐색해도 같은 외길로 되돌아오는" 구조에서 양보 반복을 막는다.
	float LastDeadlockYieldWorldTime = -TNumericLimits<float>::Max();

	// 길 터주기로 이동 중인지(TryStepAsideFromNode 참고). 이 경로의 마지막 노드에 도착하면 FinalHop으로
	// 넘어가는 대신 아래 두 값으로 원래 목표를 다시 계획한다.
	bool bIsSteppingAside = false;
	TWeakObjectPtr<AFactoryNavWaypoint> StepAsideResumeTarget;
	FVector StepAsideResumeFinalHopTarget = FVector::ZeroVector;

	UFactoryWaypointNavigationSubsystem* GetWaypointNavSubsystem() const;

	// 타이머 콜백 — TravelPhase에 따라 그래프 구간/FinalHop 판정 중 하나로 위임한다.
	void RunSafetyTraceCheck();
	// 그래프 구간(TraversingGraph) — 라인트레이스 + 타입 기반 분기(Broken/이종타입 Moving은 즉시 재탐색,
	// 그 외는 Pause) + 상호 교착 방지 우선순위 + Pause 장시간 지속 시 재탐색.
	void RunGraphSegmentTraceCheck(class AFactoryAIController* AIController);
	// FinalHop — 면(박스) 트레이스로 정면 감지, 감지되면 Pause만(새 이동 없음), 도착 시 자동 비활성.
	void RunFinalHopAreaTraceCheck(class AFactoryAIController* AIController);
	void EnterOrMaintainPause(class AFactoryAIController* AIController, const AFactoryAgentBase* DetectedAgent, float Distance);
	void ResumeFromPause(class AFactoryAIController* AIController, const TCHAR* Reason);
	// 사용자 요청(2026-08-07) — bShowSafetyTraceDebug가 켜져 있을 때만 트레이스 선/히트 지점을 그린다.
	// 그리기 자체는 서버/클라이언트 구분 없이 그 화면에서 도는 트레이스만 반영한다.
	void DrawSafetyTraceDebug(const FVector& Start, const FVector& End, bool bHit, const FVector& ImpactPoint) const;
	void PublishSafetyDetectionEvent(const AFactoryAgentBase* DetectedAgent, float Distance) const;

	// WaypointRetryIntervalSeconds 후 같은 요청을 다시 시도.
	void RetryWaypointRoute();

	// WaitboundRecheckIntervalSeconds 후 CanProceedFromWaitbound()를 다시 확인 — 통과하면 예약을 반납하고
	// FinalHop으로 넘어가고, 아니면 다시 같은 간격으로 재예약한다.
	void RecheckWaitboundClearance();

	FTimerHandle SafetyTraceTimerHandle;
	FTimerHandle WaypointRetryTimerHandle;
	FTimerHandle WaitboundRecheckTimerHandle;
	// Waitbound 노드에서 대기 중인지 — true인 동안은 해당 노드 예약을 반납하지 않는다(다른 로봇 진입 방지).
	bool bAwaitingWaitboundClearance = false;
	// TryBeginTurnInPlaceBeforeMoving이 세팅 — true인 동안 Tick이 제자리 회전을 진행하고, BlockedTimer
	// 안전망(정지 상태로 오인)에서도 제외한다(Waitbound/다음 홉 재시도와 동일한 이유).
	bool bIsTurningInPlace = false;
	// true면 회전 완료 시 PendingTurnMoveDestination으로 이동 요청(TryBeginTurnInPlaceBeforeMoving),
	// false면 회전만 하고 끝(BeginTurnInPlaceToFaceRotation).
	bool bTurnInPlaceHasPendingMove = false;
	float PendingTurnTargetYaw = 0.f;
	FVector PendingTurnMoveDestination = FVector::ZeroVector;
	bool bPendingTurnMovePreciseArrival = false;
	// Pause 상태가 얼마나 지속됐는지(그래프 구간 재탐색 타임아웃 판정용) — Pause 진입/해제 시 리셋.
	float PauseAccumulatedSeconds = 0.f;
	// 버그 수정 — PendingRetryTargetWaypoint가 nullptr인 게 "마커 기준 동적 탐색 재시도 대기 중"이라는
	// 유효한 상태가 되면서, PendingRetryTargetWaypoint 자체의 null 여부로는 "재시도가 예약돼 있는지"를
	// 더 이상 판별할 수 없다. 이 플래그로 별도 판별한다.
	bool bHasPendingWaypointRetry = false;
	TWeakObjectPtr<AFactoryNavWaypoint> PendingRetryTargetWaypoint;
	FVector PendingRetryFinalHopTarget = FVector::ZeroVector;

	// BeginPlay에서 자식 컴포넌트 중 USafetyTraceMarkerComponent만 모아 캐싱(StorageShelf::SlotMarkers와 동일 패턴).
	UPROPERTY()
	TArray<TObjectPtr<USafetyTraceMarkerComponent>> SafetyTraceMarkers;

	// TryRequestWaypointRoute가 채우고 TryHandleWaypointRouteArrival/AbandonWaypointRouteAndReroute가 소비하는
	// 진행 중 경로 상태. 서버 전용 부기 값(리플리케이트 안 함) — CurrentAssignment와 동일한 근거.
	TArray<TWeakObjectPtr<AFactoryNavWaypoint>> PendingWaypointRoute;
	int32 WaypointRouteIndex = 0;
	// TryExtendLookaheadReservations가 관리 — 현재 실제로 예약을 쥐고 있는 가장 먼 인덱스(WaypointRouteIndex
	// 이상). 룩어헤드가 아직 못 미쳤으면 WaypointRouteIndex와 같다.
	int32 WaypointReservedUpToIndex = 0;

	// 버그 수정(사용자 리포트, 2026-08-07 — 마주오는 로봇끼리 서로 밀치고 통과) — 지금 쥐고 있는 예약
	// 범위는 [WaypointRouteIndex - 1, WaypointReservedUpToIndex]다. 예전엔 도착한 노드를 즉시 반납해
	// [WaypointRouteIndex, ...]만 쥐었는데, 그러면 A가 1->2로 갈 때 1이 비어 있고 B가 2->1로 갈 때 2가
	// 비어 있어 **두 로봇이 같은 간선을 반대 방향으로 통과해도 예약 충돌이 전혀 발생하지 않았다**
	// (자리 맞바꾸기 = swap conflict). 출발 노드를 목표 노드 도착 시점까지 계속 쥐고 있으면 마주 오는
	// 로봇이 두 노드 중 어느 것도 잡지 못해 구간 진입 자체가 막힌다. 노드만 예약해도 간선 예약과 같은
	// 효과가 나므로 별도 간선 테이블을 두지 않는다.
	// 반납은 이 함수 하나로 통일한다 — 반납 시점이 3곳(도착/조기전환/경로포기)에 흩어져 있어 한 곳만
	// 고치면 바로 어긋난다.
	void ReleaseWaypointReservations(int32 FromIndex, int32 ToIndex);

	// 버그 수정(사용자 리포트, 2026-08-07) — 트레일링 예약이 정면 통과는 막았지만, 대신 마주친 두 대가
	// 서로의 노드를 쥔 채 기다리는 교착이 매번 발생하고 해소 수단이 NextHopWaitTimeoutSeconds(8초)
	// 타임아웃뿐이라 조우 한 번에 8초를 버렸다(실기 로그에서 2-사이클 6쌍 확인). 이건 기다릴 게 아니라
	// 즉시 감지할 수 있는 상황이다 — "내가 기다리는 노드의 점유자 → 그가 기다리는 노드의 점유자 → ..."
	// 사슬을 따라가 나로 되돌아오면 순환이다. 순환이면 사슬 전원을 OutCycle에 담고 true.
	// 사슬 전원이 같은 순환을 관측하므로 각자 같은 판단(해시 최소값이 양보)을 내려 정확히 한 대만 양보한다.
	bool TryDetectReservationDeadlock(TArray<AFactoryAgentBase*>& OutCycle);
	// 순환에서 내가 양보 대상일 때 — 1단계로 우회 경로를 다시 짜고, 우회로가 없으면 2단계로 길을 터준다.
	void YieldForReservationDeadlock(const TArray<AFactoryAgentBase*>& Cycle, AFactoryNavWaypoint* ContestedNode);

	// 사용자 지시(2026-08-07) — 우선순위가 낮은 쪽이 **목표로 가는 경로를 잠시 보류하고 옆으로 비켜서서**
	// 상대가 지나갈 길을 여는 동작. 예약만 반납하는 양보로는 부족했다(내가 서 있는 자리 자체가 길목이면
	// 상대는 나를 밀 뿐이다 — 실측: Atlas-03이 Atlas-08을 계속 밀침). 지금 서 있는 노드의 이웃 중
	// 비어 있고 상대의 남은 경로에도 없는 노드를 골라 "2노드 임시 경로"로 이동하고, 도착하면 원래
	// 목표로 다시 계획한다(bIsSteppingAside가 그 도착 처리를 FinalHop 대신 재계획으로 돌린다).
	bool TryStepAsideFromNode(AFactoryNavWaypoint* CurrentNode, const AFactoryNavWaypoint* ContestedNode,
		const AFactoryAgentBase* Blocker, AFactoryNavWaypoint* ResumeTarget, const FVector& ResumeFinalHopTarget);
	FVector PendingFinalHopTarget = FVector::ZeroVector;
	EWaypointTravelPhase TravelPhase = EWaypointTravelPhase::None;
	// MaxFinalHopRerouteAttempts 카운터. 최종 홉에 실제로 도착하면(TryHandleWaypointRouteArrival) 0으로
	// 되돌아가므로, 한 번쯤 지나가던 로봇에 막혔다가 회복하는 정상 상황은 누적되지 않는다.
	int32 FinalHopRerouteAttempts = 0;
};
