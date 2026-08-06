// Copyright Epic Games, Inc. All Rights Reserved.

#include "Navigation/FactoryWaypointNavigationSubsystem.h"
#include "Atlas_CyberDepot.h"
#include "Navigation/FactoryNavWaypoint.h"
#include "Agent/FactoryAgentBase.h"
#include "Assignment/SmartFactoryManager.h"
#include "Kismet/GameplayStatics.h"
#include "HAL/IConsoleManager.h"

namespace
{
	const TCHAR* AgentTypeToAuditLabel(EActorType AgentType)
	{
		switch (AgentType)
		{
		case EActorType::AtlasRobot:     return TEXT("아틀라스");
		case EActorType::TransportRobot: return TEXT("배송로봇");
		case EActorType::NPCHuman:       return TEXT("NPC");
		default:                         return TEXT("알 수 없는 타입");
		}
	}

	// 감사 로그는 사람이 에디터에서 그 노드를 찾아 배선을 고치라고 찍는 것이라, 오브젝트 이름만으로는
	// 쓸모가 없다 — 좌표(뷰포트에서 찾는 수단)와 Access(막다른 노드가 설계상 정상인지 판단하는 근거)를
	// 함께 붙인다.
	FString DescribeWaypointForAudit(const AFactoryNavWaypoint* Waypoint)
	{
		if (!Waypoint)
		{
			return TEXT("(null)");
		}

		TArray<FString> AccessParts;
		if (Waypoint->HasAccessFlag(EWaypointAccess::Inbound))   { AccessParts.Add(TEXT("In")); }
		if (Waypoint->HasAccessFlag(EWaypointAccess::Outbound))  { AccessParts.Add(TEXT("Out")); }
		if (Waypoint->HasAccessFlag(EWaypointAccess::Waitbound)) { AccessParts.Add(TEXT("Wait")); }
		if (AccessParts.Num() == 0)                              { AccessParts.Add(TEXT("Common")); }

		const FVector Location = Waypoint->GetActorLocation();
		return FString::Printf(TEXT("%s[%s](X=%.0f Y=%.0f)"),
			*Waypoint->GetName(), *FString::Join(AccessParts, TEXT("+")), Location.X, Location.Y);
	}

	// 끊긴 구역이 넓으면 목록이 길어진다 — 개수는 정확히 알리고 이름은 앞쪽 일부만 남긴다.
	// 버그 수정(사용자 리포트, 2026-08-07) — 정렬 없이 그대로 찍었더니 같은 명령을 반복 실행할 때마다
	// 나오는 이름이 달라졌다(집합/맵 순회 순서에 의존). 고쳐야 할 노드를 좌표로 찾아가는 로그인데
	// 순서가 흔들리면 어디까지 봤는지 추적이 안 되고, 잘려나간 뒷부분은 영영 못 본다. Y→X 순으로
	// 정렬해 레벨에서 같은 줄에 있는 노드가 로그에서도 붙어 나오게 한다.
	FString JoinWaypointsForAudit(TArray<AFactoryNavWaypoint*> Waypoints, int32 MaxEntries = 64)
	{
		Waypoints.Sort([](const AFactoryNavWaypoint& A, const AFactoryNavWaypoint& B)
		{
			const FVector LocationA = A.GetActorLocation();
			const FVector LocationB = B.GetActorLocation();
			if (!FMath::IsNearlyEqual(LocationA.Y, LocationB.Y))
			{
				return LocationA.Y < LocationB.Y;
			}
			return LocationA.X < LocationB.X;
		});

		FString Result;
		const int32 ShownCount = FMath::Min(Waypoints.Num(), MaxEntries);
		for (int32 Index = 0; Index < ShownCount; ++Index)
		{
			if (Index > 0)
			{
				Result += TEXT(", ");
			}
			Result += DescribeWaypointForAudit(Waypoints[Index]);
		}
		if (Waypoints.Num() > ShownCount)
		{
			Result += FString::Printf(TEXT(" …외 %d개"), Waypoints.Num() - ShownCount);
		}
		return Result;
	}
}

// 배선을 고친 뒤 에디터를 껐다 켜지 않고 바로 재검사할 수 있게 콘솔 명령으로도 노출한다.
static FAutoConsoleCommandWithWorld GAuditNavGraphCommand(
	TEXT("Atlas.Nav.AuditGraph"),
	TEXT("웨이포인트 그래프 연결성을 감사해 메인 격자와 오갈 수 없는 노드를 좌표와 함께 출력한다."),
	FConsoleCommandWithWorldDelegate::CreateLambda([](UWorld* World)
	{
		const UFactoryWaypointNavigationSubsystem* NavSubsystem =
			World ? World->GetSubsystem<UFactoryWaypointNavigationSubsystem>() : nullptr;
		if (!NavSubsystem)
		{
			UE_LOG(LogFactoryDispatch, Warning, TEXT("[NavAudit] 내비게이션 서브시스템을 찾지 못했다 — PIE 실행 중인지 확인"));
			return;
		}
		NavSubsystem->AuditGraphConnectivity(EActorType::AtlasRobot);
		NavSubsystem->AuditGraphConnectivity(EActorType::TransportRobot);
	}));

void UFactoryWaypointNavigationSubsystem::OnWorldBeginPlay(UWorld& InWorld)
{
	Super::OnWorldBeginPlay(InWorld);

	TArray<AActor*> FoundWaypoints;
	UGameplayStatics::GetAllActorsOfClass(&InWorld, AFactoryNavWaypoint::StaticClass(), FoundWaypoints);

	AllWaypoints.Reset(FoundWaypoints.Num());
	for (AActor* Actor : FoundWaypoints)
	{
		if (AFactoryNavWaypoint* Waypoint = Cast<AFactoryNavWaypoint>(Actor))
		{
			AllWaypoints.Add(Waypoint);
		}
	}

	// 턴 페널티 기준값 — 그래프 전체 간선 길이의 평균(헤더의 AverageEdgeLength 주석 참고).
	// 양방향으로 배선된 간선은 양쪽에서 한 번씩 세지만, 평균이므로 결과에 영향이 없다.
	double TotalEdgeLength = 0.0;
	int32 EdgeCount = 0;
	// 후보 가지치기용 진입 차수 집계(헤더의 NodesWithoutIncomingEdges 주석 참고) — 여기서 "간선이 하나
	// 이상 들어오는 노드"를 모아두고, 아래에서 전체 노드와의 차집합으로 뒤집는다.
	TSet<TObjectPtr<AFactoryNavWaypoint>> NodesWithIncomingEdges;
	NodesWithoutOutgoingEdges.Reset();
	NodesWithoutIncomingEdges.Reset();
	for (const TObjectPtr<AFactoryNavWaypoint>& Waypoint : AllWaypoints)
	{
		if (!Waypoint)
		{
			continue;
		}
		bool bHasOutgoingEdge = false;
		for (const TObjectPtr<AFactoryNavWaypoint>& Neighbor : Waypoint->ConnectedWaypoints)
		{
			if (Neighbor)
			{
				TotalEdgeLength += FVector::Dist(Waypoint->GetActorLocation(), Neighbor->GetActorLocation());
				++EdgeCount;
				bHasOutgoingEdge = true;
				NodesWithIncomingEdges.Add(Neighbor);
			}
		}
		if (!bHasOutgoingEdge)
		{
			NodesWithoutOutgoingEdges.Add(Waypoint);
		}
	}
	for (const TObjectPtr<AFactoryNavWaypoint>& Waypoint : AllWaypoints)
	{
		if (Waypoint && !NodesWithIncomingEdges.Contains(Waypoint))
		{
			NodesWithoutIncomingEdges.Add(Waypoint);
		}
	}
	AverageEdgeLength = (EdgeCount > 0) ? static_cast<float>(TotalEdgeLength / EdgeCount) : 0.f;

	UE_LOG(LogFactoryDispatch, Log, TEXT("[Nav] 웨이포인트 그래프 캐싱 완료 — 노드 %d개, 간선 %d개, 평균 간선 길이 %.1f(턴 페널티 기준값)"),
		AllWaypoints.Num(), EdgeCount, AverageEdgeLength);

	// 배선이 끊겨 있으면 그 뒤의 모든 경로 실패가 이 한 가지 원인에서 파생되므로, 세션 시작 시점에
	// 먼저 알린다(정상이면 타입당 두 줄뿐이라 로그를 어지럽히지 않는다).
	AuditGraphConnectivity(EActorType::AtlasRobot);
	AuditGraphConnectivity(EActorType::TransportRobot);
}

void UFactoryWaypointNavigationSubsystem::AuditGraphConnectivity(EActorType AgentType) const
{
	const TCHAR* AgentLabel = AgentTypeToAuditLabel(AgentType);

	TArray<AFactoryNavWaypoint*> Nodes;
	for (AFactoryNavWaypoint* Waypoint : AllWaypoints)
	{
		if (Waypoint && Waypoint->IsUsableBy(AgentType))
		{
			Nodes.Add(Waypoint);
		}
	}
	if (Nodes.Num() == 0)
	{
		UE_LOG(LogFactoryDispatch, Warning,
			TEXT("[NavAudit] %s — 이 타입이 쓸 수 있는 웨이포인트가 하나도 없다(웨이포인트의 AllowedAgentTypes 확인 필요)"), AgentLabel);
		return;
	}

	const TSet<AFactoryNavWaypoint*> NodeSet(Nodes);

	// 이 타입이 쓸 수 있는 노드만 남긴 부분 그래프의 정방향/역방향 인접 리스트.
	TMap<AFactoryNavWaypoint*, TArray<AFactoryNavWaypoint*>> Forward;
	TMap<AFactoryNavWaypoint*, TArray<AFactoryNavWaypoint*>> Backward;
	Forward.Reserve(Nodes.Num());
	Backward.Reserve(Nodes.Num());
	for (AFactoryNavWaypoint* Node : Nodes)
	{
		Forward.FindOrAdd(Node);
		Backward.FindOrAdd(Node);
	}

	int32 EdgeCount = 0;
	for (AFactoryNavWaypoint* Node : Nodes)
	{
		for (const TObjectPtr<AFactoryNavWaypoint>& NeighborPtr : Node->ConnectedWaypoints)
		{
			AFactoryNavWaypoint* Neighbor = NeighborPtr;
			if (!Neighbor || !NodeSet.Contains(Neighbor))
			{
				continue;
			}
			Forward[Node].Add(Neighbor);
			Backward[Neighbor].Add(Node);
			++EdgeCount;
		}
	}

	auto CollectReachable = [](const TMap<AFactoryNavWaypoint*, TArray<AFactoryNavWaypoint*>>& Adjacency,
		AFactoryNavWaypoint* Root, TSet<AFactoryNavWaypoint*>& OutVisited)
	{
		OutVisited.Reset();
		OutVisited.Add(Root);
		TArray<AFactoryNavWaypoint*> Stack;
		Stack.Add(Root);
		while (Stack.Num() > 0)
		{
			AFactoryNavWaypoint* Current = Stack.Pop();
			const TArray<AFactoryNavWaypoint*>* Neighbors = Adjacency.Find(Current);
			if (!Neighbors)
			{
				continue;
			}
			for (AFactoryNavWaypoint* Neighbor : *Neighbors)
			{
				bool bAlreadyVisited = false;
				OutVisited.Add(Neighbor, &bAlreadyVisited);
				if (!bAlreadyVisited)
				{
					Stack.Add(Neighbor);
				}
			}
		}
	};

	// 강한 연결 요소 분해 — 어떤 노드 N의 SCC는 "N에서 갈 수 있는 집합"과 "N으로 올 수 있는 집합"의
	// 교집합이다. SCC끼리는 서로 겹치지 않으므로 이미 분류된 노드는 건너뛰면 되고, 그래서 반복 횟수가
	// 노드 수가 아니라 SCC 개수에 비례한다(정상 그래프면 사실상 1~2회).
	TSet<AFactoryNavWaypoint*> Assigned;
	TArray<TArray<AFactoryNavWaypoint*>> Components;
	TSet<AFactoryNavWaypoint*> ForwardSet;
	TSet<AFactoryNavWaypoint*> BackwardSet;
	for (AFactoryNavWaypoint* Node : Nodes)
	{
		if (Assigned.Contains(Node))
		{
			continue;
		}
		CollectReachable(Forward, Node, ForwardSet);
		CollectReachable(Backward, Node, BackwardSet);

		TArray<AFactoryNavWaypoint*>& Component = Components.AddDefaulted_GetRef();
		for (AFactoryNavWaypoint* Candidate : ForwardSet)
		{
			if (BackwardSet.Contains(Candidate))
			{
				Component.Add(Candidate);
				Assigned.Add(Candidate);
			}
		}
	}

	int32 MainIndex = 0;
	for (int32 Index = 1; Index < Components.Num(); ++Index)
	{
		if (Components[Index].Num() > Components[MainIndex].Num())
		{
			MainIndex = Index;
		}
	}
	const TArray<AFactoryNavWaypoint*>& MainComponent = Components[MainIndex];

	TSet<AFactoryNavWaypoint*> ReachableFromMain;
	TSet<AFactoryNavWaypoint*> CanReachMain;
	CollectReachable(Forward, MainComponent[0], ReachableFromMain);
	CollectReachable(Backward, MainComponent[0], CanReachMain);

	// 사용자 확인(2026-08-07) — 레벨의 배선 규약은 다음과 같다. 이걸 모르면 정상 노드를 전부 이상으로
	// 신고하게 되므로(Inbound는 죄다 "빠져나갈 수 없는 노드", Outbound는 죄다 "도달할 수 없는 노드")
	// 감사 기준 자체에 규약을 넣는다.
	//   - Outbound: 자기 → 가장 가까운 Common 편도. Common은 되돌려 연결하지 않는다(들어오는 간선 0 = 소스).
	//   - Inbound : 가장 가까운 Common → 자기 편도. 자기는 아무 데도 연결하지 않는다(나가는 간선 0 = 싱크).
	//   - Common  : 격자로 서로 양방향.
	// 혼잡한 백본에서 빠져나와 접촉 없는 공간을 거쳐 작업 마커로 들어가게 하려는 의도적 구조다.
	// 따라서 소스/싱크는 정의상 메인 SCC에 속할 수 없다 — "메인 격자와 오갈 수 있는가"가 아니라
	// "제 역할을 할 수 있는가"로 판정해야 한다.
	//   - 소스(Outbound)는 메인 격자에 **도달할 수 있어야** 한다(못 하면 마커를 떠난 로봇이 갇힌다).
	//   - 싱크(Inbound)는 메인 격자에서 **도달될 수 있어야** 한다(못 하면 그 마커로 아무도 못 간다).
	const TSet<AFactoryNavWaypoint*> MainSet(MainComponent);

	TArray<AFactoryNavWaypoint*> UnreachableSinks;   // 마커 진입 노드인데 격자에서 못 들어감
	TArray<AFactoryNavWaypoint*> DeadSources;        // 마커 이탈 노드인데 격자로 못 나감
	TArray<AFactoryNavWaypoint*> StrandedBackbone;   // 소스/싱크가 아닌데 격자와 끊긴 노드
	TArray<AFactoryNavWaypoint*> ConventionBreaches; // 규약 위반(Outbound에 들어오는 간선, Inbound에 나가는 간선)
	int32 HealthySourceCount = 0;
	int32 HealthySinkCount = 0;

	for (AFactoryNavWaypoint* Node : Nodes)
	{
		const int32 OutDegree = Forward[Node].Num();
		const int32 InDegree = Backward[Node].Num();
		const bool bFlaggedInbound = Node->HasAccessFlag(EWaypointAccess::Inbound);
		const bool bFlaggedOutbound = Node->HasAccessFlag(EWaypointAccess::Outbound);

		// 규약 위반은 연결성과 별개로 본다 — 경로가 뚫려 있어도 로봇이 이탈 레인으로 역주행해 들어가거나
		// 진입 레인에서 백본으로 새는 통로가 생긴다.
		// 버그 수정(사용자 리포트, 2026-08-07) — 처음엔 "Out에 들어오는 간선이 있으면 위반"으로 셌는데,
		// 레인이 Out 노드 여러 개의 사슬로 깔려 있어(실측: X=-50에 Y=720~1200으로 이어지는 열) 레인 내부
		// 연결까지 전부 위반으로 잡혔다(108건). 같은 역할끼리의 연결은 레인 그 자체다 — 백본(Common)이
		// 이탈 레인을 가리키거나 진입 레인이 백본을 가리키는 **역할이 다른 방향의** 간선만 위반이다.
		if (bFlaggedOutbound && !bFlaggedInbound)
		{
			for (const AFactoryNavWaypoint* Predecessor : Backward[Node])
			{
				if (!Predecessor->HasAccessFlag(EWaypointAccess::Outbound))
				{
					ConventionBreaches.Add(Node);
					break;
				}
			}
		}
		else if (bFlaggedInbound && !bFlaggedOutbound)
		{
			for (const AFactoryNavWaypoint* Successor : Forward[Node])
			{
				if (!Successor->HasAccessFlag(EWaypointAccess::Inbound))
				{
					ConventionBreaches.Add(Node);
					break;
				}
			}
		}

		if (MainSet.Contains(Node))
		{
			continue;
		}

		const bool bCanEnter = ReachableFromMain.Contains(Node);
		const bool bCanLeave = CanReachMain.Contains(Node);

		// 싱크(나가는 간선 0)는 격자에서 들어갈 수만 있으면 정상이다.
		if (OutDegree == 0)
		{
			if (bCanEnter) { ++HealthySinkCount; }
			else           { UnreachableSinks.Add(Node); }
			continue;
		}
		// 소스(들어오는 간선 0)는 격자로 나갈 수만 있으면 정상이다.
		if (InDegree == 0)
		{
			if (bCanLeave) { ++HealthySourceCount; }
			else           { DeadSources.Add(Node); }
			continue;
		}
		// 양쪽 간선이 다 있는데 메인 격자 밖이면 그 자체가 이상이다(백본에서 떨어져 나온 조각).
		StrandedBackbone.Add(Node);
	}

	UE_LOG(LogFactoryDispatch, Log,
		TEXT("[NavAudit] %s — 사용 가능 노드 %d/%d개, 간선 %d개 / 메인 격자 %d개, 정상 이탈(Out) %d개, 정상 진입(In) %d개"),
		AgentLabel, Nodes.Num(), AllWaypoints.Num(), EdgeCount, MainComponent.Num(), HealthySourceCount, HealthySinkCount);

	if (UnreachableSinks.Num() == 0 && DeadSources.Num() == 0 && StrandedBackbone.Num() == 0 && ConventionBreaches.Num() == 0)
	{
		UE_LOG(LogFactoryDispatch, Log, TEXT("[NavAudit] %s — 배선 이상 없음"), AgentLabel);
		return;
	}

	if (UnreachableSinks.Num() > 0)
	{
		UE_LOG(LogFactoryDispatch, Error,
			TEXT("[NavAudit] %s — 진입 불가 노드 %d개: 메인 격자에서 여기로 오는 경로가 없다. 이 노드를 목표로 삼으면 '경로 없음'이 뜨고, 로봇은 그래프를 벗어나 직행한다. 가장 가까운 Common이 이 노드를 연결하고 있는지 확인: %s"),
			AgentLabel, UnreachableSinks.Num(), *JoinWaypointsForAudit(UnreachableSinks));
	}
	if (DeadSources.Num() > 0)
	{
		UE_LOG(LogFactoryDispatch, Error,
			TEXT("[NavAudit] %s — 이탈 불가 노드 %d개: 여기서 메인 격자로 나가는 경로가 없다. 이 노드로 이탈한 로봇은 이후 모든 경로 탐색이 실패한다. 이 노드가 가장 가까운 Common을 연결하고 있는지 확인: %s"),
			AgentLabel, DeadSources.Num(), *JoinWaypointsForAudit(DeadSources));
	}
	if (StrandedBackbone.Num() > 0)
	{
		UE_LOG(LogFactoryDispatch, Error,
			TEXT("[NavAudit] %s — 격자에서 떨어져 나온 노드 %d개: 양방향 간선을 가졌는데 메인 격자와 서로 오갈 수 없다(별도의 섬): %s"),
			AgentLabel, StrandedBackbone.Num(), *JoinWaypointsForAudit(StrandedBackbone));
	}
	if (ConventionBreaches.Num() > 0)
	{
		UE_LOG(LogFactoryDispatch, Warning,
			TEXT("[NavAudit] %s — 배선 규약 위반 %d개: 백본(Common)이 이탈 레인을 가리키거나 진입 레인이 백본을 가리킨다(역주행/누수 통로): %s"),
			AgentLabel, ConventionBreaches.Num(), *JoinWaypointsForAudit(ConventionBreaches));
	}

	// 사용자 리포트(2026-08-07) — 위 항목들은 "어디가 끊겼는지"만 알려주고 "무엇 때문에 끊겼는지"는
	// 알려주지 않는다. 실측에서 배송로봇은 그래프가 멀쩡한데(격자 이탈 0개) 아틀라스만 북쪽 구역 48개가
	// 통째로 섬이 됐다 — 배선이 아니라 그 사이를 잇는 노드의 AllowedAgentTypes에서 이 타입 비트가 꺼져
	// 있던 것이 원인이었다. 문제 노드에 실제로 배선은 돼 있으나 타입 필터에 걸려 잘려나간 이웃을
	// 역추적해, 어느 웨이포인트의 AllowedAgentTypes를 열어야 하는지 이름과 좌표로 짚어준다.
	TArray<AFactoryNavWaypoint*> ProblemNodes;
	ProblemNodes.Append(UnreachableSinks);
	ProblemNodes.Append(DeadSources);
	ProblemNodes.Append(StrandedBackbone);
	if (ProblemNodes.Num() == 0)
	{
		return;
	}

	const TSet<AFactoryNavWaypoint*> ProblemSet(ProblemNodes);
	TSet<AFactoryNavWaypoint*> BlockedBridges;
	for (AFactoryNavWaypoint* Waypoint : AllWaypoints)
	{
		if (!Waypoint)
		{
			continue;
		}
		const bool bWaypointUsable = NodeSet.Contains(Waypoint);
		for (const TObjectPtr<AFactoryNavWaypoint>& NeighborPtr : Waypoint->ConnectedWaypoints)
		{
			AFactoryNavWaypoint* Neighbor = NeighborPtr;
			if (!Neighbor)
			{
				continue;
			}
			// 문제 노드에서 나가는 간선이 타입 필터에 막힌 경우 → 막은 쪽은 이웃.
			if (bWaypointUsable && ProblemSet.Contains(Waypoint) && !NodeSet.Contains(Neighbor))
			{
				BlockedBridges.Add(Neighbor);
			}
			// 문제 노드로 들어오는 간선이 타입 필터에 막힌 경우 → 막은 쪽은 그 앞 노드.
			if (!bWaypointUsable && ProblemSet.Contains(Neighbor))
			{
				BlockedBridges.Add(Waypoint);
			}
		}
	}

	// 사용자 리포트(2026-08-07) — 처음엔 이 목록을 "여기 비트를 켜면 해결된다"로 단정해 찍었는데,
	// 실제 원인은 백본(Common) 간선 누락이었고 사용자가 그쪽을 고쳐 해결했다(간선 12개 추가로 섬 42개가
	// 메인 격자에 흡수, AllowedAgentTypes는 전혀 건드리지 않음). 타입 필터에 막힌 이웃이 있다는 것과
	// 그게 원인이라는 것은 다르다 — 전용 레인이 문제 구역에 인접해 있으면 늘 걸리기 때문이다. 두 갈래를
	// 모두 제시하고, 전용 레인(In/Out)을 여는 건 설계 의도를 바꾸는 선택임을 함께 알린다.
	if (BlockedBridges.Num() > 0)
	{
		UE_LOG(LogFactoryDispatch, Error,
			TEXT("[NavAudit] %s — 원인 후보 (1) 백본(Common) 간선 누락: 위 노드들을 격자에 잇는 ConnectedWaypoints가 빠졌는지 먼저 확인. (2) 타입 필터: 배선은 이어져 있으나 %s가 못 쓰는 인접 노드 %d개 — 단 이쪽은 대부분 전용 레인이라 비트를 켜면 설계 의도(전용 통로)가 바뀐다: %s"),
			AgentLabel, AgentLabel, BlockedBridges.Num(), *JoinWaypointsForAudit(BlockedBridges.Array()));
	}
	else
	{
		UE_LOG(LogFactoryDispatch, Error,
			TEXT("[NavAudit] %s — 위 노드들에는 타입 필터로 잘린 연결도 없다: ConnectedWaypoints 배선 자체가 누락된 것이다"),
			AgentLabel);
	}
}

AFactoryNavWaypoint* UFactoryWaypointNavigationSubsystem::FindNearestWaypoint(const FVector& Location, EActorType AgentType) const
{
	AFactoryNavWaypoint* Nearest = nullptr;
	float NearestDistSq = TNumericLimits<float>::Max();

	for (AFactoryNavWaypoint* Waypoint : AllWaypoints)
	{
		if (!Waypoint || !Waypoint->IsUsableBy(AgentType))
		{
			continue;
		}

		const float DistSq = FVector::DistSquared(Waypoint->GetActorLocation(), Location);
		if (DistSq < NearestDistSq)
		{
			NearestDistSq = DistSq;
			Nearest = Waypoint;
		}
	}

	return Nearest;
}

AFactoryNavWaypoint* UFactoryWaypointNavigationSubsystem::FindNearestStartCandidate(const FVector& Location, EActorType AgentType) const
{
	AFactoryNavWaypoint* Nearest = nullptr;
	float NearestDistSq = TNumericLimits<float>::Max();

	for (AFactoryNavWaypoint* Waypoint : AllWaypoints)
	{
		// FindPathFromNearestReachable의 후보 구성 조건과 같아야 의미가 있다.
		if (!Waypoint || !Waypoint->IsUsableBy(AgentType) || NodesWithoutOutgoingEdges.Contains(Waypoint))
		{
			continue;
		}

		const float DistSq = FVector::DistSquared2D(Waypoint->GetActorLocation(), Location);
		if (DistSq < NearestDistSq)
		{
			NearestDistSq = DistSq;
			Nearest = Waypoint;
		}
	}

	return Nearest;
}

bool UFactoryWaypointNavigationSubsystem::FindPathFromNearestReachable(const FVector& Location, AFactoryNavWaypoint* Target, AFactoryAgentBase* RequestingAgent, TArray<AFactoryNavWaypoint*>& OutRoute, bool bIgnoreOccupancy, AFactoryNavWaypoint* FixedStartWaypoint, bool bLogFailure) const
{
	OutRoute.Reset();
	if (!Target || !RequestingAgent)
	{
		return false;
	}

	const EActorType AgentType = RequestingAgent->AgentType;

	// 버그 수정(사용자 리포트, 2026-08-07) — 시작점이 확정돼 있으면(그래프 이동 중 재탐색) 아래 후보
	// 탐색/정렬을 통째로 건너뛴다. 헤더 주석 참고 — 그 정렬은 마커에서 이탈할 때만 옳고, 그래프
	// 한복판에서는 로봇이 서 있는 노드를 무시하고 먼 노드를 앵커로 잡아 격자를 가로지르게 만들었다.
	if (FixedStartWaypoint)
	{
		if (FixedStartWaypoint == Target)
		{
			OutRoute.Add(Target);
			return true;
		}
		return FindPath(FixedStartWaypoint, Target, RequestingAgent, OutRoute, bIgnoreOccupancy);
	}

	// 버그 수정(사용자 리포트) — Location에 실제로 가장 가까운 사용 가능 노드가 Target 자신일 때만
	// "이미 도착" 1노드 경로를 허용한다. 아래 후보 루프가 이 확인 없이 Target 자신도 시작점 후보에
	// 포함시키면, 다른 모든 후보가(Inbound류는 설계상 나가는 연결이 없는 막다른 노드라 대부분 실패)
	// 실패했을 때 마지막으로 Target 자신이 걸려 FindPath의 Start==Target 트리비얼 케이스가 발동한다 —
	// Location이 Target과 전혀 무관하게 멀리 떨어져 있어도 "이미 도착"으로 오판해 그래프 전체를
	// 건너뛰고 FinalHop으로 직행하는 버그였다(대기실→트레이 이동 시 100% 가까운 확률로 재현 보고됨).
	AFactoryNavWaypoint* NearestToLocation = FindNearestWaypoint(Location, AgentType);
	if (NearestToLocation == Target)
	{
		OutRoute.Add(Target);
		return true;
	}

	// 버그 수정(사용자 지시) — 한때 "폴백 후보가 Location에서 너무 멀면 제외"하는 거리 가드를 넣었었다.
	// 그런데 정상적인 후보(예: 대기실 옆에서 백본까지의 첫 홉)도 실제 그래프 간격상 그 임계값보다 먼 경우가
	// 흔해서, 정상 후보가 전부 걸러지고 루프가 끝까지 밀려 결국 Target이 NearestToLocation 자신이 되는
	// 지점까지 도달 — 위의 "이미 도착" 트리비얼 케이스가 엉뚱하게 발동해 대기실 옆 노드를 목표로 오판하고
	// 그래프 전체를 건너뛰는 심각한 회귀를 냈다(모든 로봇이 대기실에서 동시 출발할 때 100% 재현). 거리
	// 가드는 완전히 제거한다 — "가까운 후보가 막혀서 더 먼 후보로 폴백"하는 문제 자체는, 이 가드가 아니라
	// (1) TryHandleWaypointRouteArrival의 다음 홉 예약 단계에서 "막힌 노드를 기다렸다 재시도"하는 방식과
	// (2) 아래 후보 루프 자체가 "점유 경합이면 다음 후보로 안 넘어가고 기다림"으로 판단하는 방식, 둘로
	// 대신 해결한다 — 두 경우 모두 다른 후보로 갈아타지 않고 원래 노드를 그대로 기다리므로, 엉뚱한
	// 후보로 빠질 여지 자체가 없다.
	// 나가는 간선이 없는 노드(규약상 Inbound 싱크)는 시작점이 될 수 없다 — 헤더의
	// NodesWithoutOutgoingEdges 주석 참고. Start==Target 트리비얼 케이스는 위에서 이미 처리했고
	// 여기 후보에는 Target 자신이 애초에 들어오지 않으므로, 걸러도 결과가 바뀌지 않는다.
	TArray<AFactoryNavWaypoint*> Candidates;
	for (AFactoryNavWaypoint* Waypoint : AllWaypoints)
	{
		if (Waypoint && Waypoint != Target && Waypoint->IsUsableBy(AgentType) && !NodesWithoutOutgoingEdges.Contains(Waypoint))
		{
			Candidates.Add(Waypoint);
		}
	}

	// 버그 수정(사용자 지시) — 단순 거리순만 쓰면 레벨 배치상 우연히 Common 백본 노드가 Inbound/Outbound
	// 전용 레인보다 마커에 더 가까울 때 공용 백본에서 마커로 바로 붙는(혹은 그 반대) 결과가 나올 수
	// 있었다. Common이 아닌 후보를 항상 먼저 시도하고, 그런 후보가 하나도 없거나 전부 도달 불가능할
	// 때만 Common으로 폴백한다.
	// 버그 수정(사용자 지시, 확정 재현) — 여기(Location 기준 시작점 탐색)는 언제나 "지금 있는 자리에서
	// 그래프로 이탈"하는 목적이라 Outbound를 우선해야 하는데, 기존 IsPureCommon() 2단계 정렬은 Inbound/
	// Outbound를 동일 취급해서 마커 근처에 Inbound가 Outbound보다 가까우면 그쪽으로 잘못 이탈했다(배송
	// 로봇이 가까운 Outbound 대신 Inbound/Common으로 이탈하는 증상으로 재현). GetDirectionalTier(true)로
	// Outbound를 0순위로 강제한다.
	// 버그 수정(사용자 리포트, 2026-08-07 4차) — tier를 정렬 1순위로 두면 **거리를 완전히 무시한다**.
	// 원래 의도는 "비슷한 거리의 후보들 사이에서 방향(Outbound)을 맞추자"였는데, 실제로는 코앞의 노드를
	// 제치고 수천 유닛 떨어진 Outbound 노드가 앵커로 뽑혔다(실측: Atlas-02가 Y=-1092에서 작업을 마쳤는데
	// Y=1850 노드를 앵커로 잡음, Transport-10이 마커 도착 직후 재탐색에서 366유닛 떨어진 노드를 앵커로
	// 잡아 9홉을 돌아 다녀옴). 평균 간선 길이 단위의 거리 밴드를 1순위로 두어, **같은 밴드(사실상 같은
	// 거리대) 안에서만** tier가 우선하게 한다 — 원래 의도는 지키고 먼 노드 선택만 막는다.
	const float CandidateBandSize = FMath::Max(AverageEdgeLength, 1.f);
	Candidates.Sort([&Location, CandidateBandSize](const AFactoryNavWaypoint& A, const AFactoryNavWaypoint& B)
	{
		const float DistA = FVector::Dist(A.GetActorLocation(), Location);
		const float DistB = FVector::Dist(B.GetActorLocation(), Location);
		const int32 BandA = FMath::FloorToInt(DistA / CandidateBandSize);
		const int32 BandB = FMath::FloorToInt(DistB / CandidateBandSize);
		if (BandA != BandB)
		{
			return BandA < BandB;
		}
		const int32 TierA = A.GetDirectionalTier(true);
		const int32 TierB = B.GetDirectionalTier(true);
		if (TierA != TierB)
		{
			return TierA < TierB;
		}
		return DistA < DistB;
	});

	// 가장 가까운 후보가 마커 진입 전용(나가는 연결 없음)이라 이번 Target으로는 막다른 길일 수 있다 —
	// 실패하면 다음으로 가까운 후보로 넘어가 실제로 뚫리는 시작점을 찾는다.
	// 버그 수정(사용자 리포트, 2026-08-07) — 예전엔 여기서 "방금 실패가 점유 때문이었는지"를 다시 확인해
	// 점유 때문이면 다음 후보로 넘어가지 않고 실패를 반환했다("이 후보가 풀릴 때까지 기다림"). 점유가
	// 벽이 아니라 비용이 된 지금은 위상적으로 연결돼 있으면 FindPath가 항상 경로를 찾으므로, 그 확인은
	// 결과가 바뀌지 않는 죽은 코드다(같은 위상에 대해 두 모드의 성공/실패가 동일). 우회는 이제 FindPath
	// 내부의 점유 페널티가 담당한다.
	for (AFactoryNavWaypoint* Candidate : Candidates)
	{
		if (FindPath(Candidate, Target, RequestingAgent, OutRoute, bIgnoreOccupancy))
		{
			return true;
		}
	}

	UE_CLOG(bLogFailure, LogFactoryDispatch, Warning,
		TEXT("[Nav] %s 시작점 후보 %d개가 전부 실패 — %s로 들어가는 그래프 경로가 없다(콘솔 `Atlas.Nav.AuditGraph`로 끊긴 배선 확인)"),
		*RequestingAgent->DisplayName, Candidates.Num(), *Target->GetName());
	return false;
}

bool UFactoryWaypointNavigationSubsystem::FindPathToNearestMarkerWaypoint(const FVector& StartLocation, const FVector& MarkerLocation, AFactoryAgentBase* RequestingAgent, TArray<AFactoryNavWaypoint*>& OutRoute, AFactoryNavWaypoint* FixedStartWaypoint) const
{
	OutRoute.Reset();
	if (!RequestingAgent)
	{
		return false;
	}

	const EActorType AgentType = RequestingAgent->AgentType;

	// 들어오는 간선이 없는 노드(규약상 Outbound 소스)는 도착 목표가 될 수 없다 — 헤더의
	// NodesWithoutIncomingEdges 주석 참고. 마커 옆의 이탈 레인이 진입 레인보다 가까울 때 그쪽이 먼저
	// 목표로 뽑혀 그래프 전체를 훑고 실패하던 낭비가 여기서 사라진다.
	TArray<AFactoryNavWaypoint*> Candidates;
	for (AFactoryNavWaypoint* Waypoint : AllWaypoints)
	{
		if (Waypoint && Waypoint->IsUsableBy(AgentType) && !NodesWithoutIncomingEdges.Contains(Waypoint))
		{
			Candidates.Add(Waypoint);
		}
	}

	// 버그 수정(사용자 지시) — Common보다 전용 레인을 항상 먼저 시도한다(마커 코앞에서 공용 백본으로
	// 바로 붙는 걸 방지). 버그 수정(사용자 지시, 확정 재현) — 여기(MarkerLocation 기준 도착지 탐색)는
	// 언제나 "마커로 진입"하는 목적이라 Inbound를 우선해야 한다 — FindPathFromNearestReachable과
	// 대칭으로 GetDirectionalTier(false)를 써서 Inbound를 0순위로 강제한다(Outbound가 더 가까워도
	// 진입용으로 쓰지 않음).
	// 위 FindPathFromNearestReachable과 같은 이유로 거리 밴드를 정렬 1순위로 둔다(2026-08-07 4차).
	const float CandidateBandSize = FMath::Max(AverageEdgeLength, 1.f);
	Candidates.Sort([&MarkerLocation, CandidateBandSize](const AFactoryNavWaypoint& A, const AFactoryNavWaypoint& B)
	{
		const float DistA = FVector::Dist(A.GetActorLocation(), MarkerLocation);
		const float DistB = FVector::Dist(B.GetActorLocation(), MarkerLocation);
		const int32 BandA = FMath::FloorToInt(DistA / CandidateBandSize);
		const int32 BandB = FMath::FloorToInt(DistB / CandidateBandSize);
		if (BandA != BandB)
		{
			return BandA < BandB;
		}
		const int32 TierA = A.GetDirectionalTier(false);
		const int32 TierB = B.GetDirectionalTier(false);
		if (TierA != TierB)
		{
			return TierA < TierB;
		}
		return DistA < DistB;
	});

	// 마커에 가까운 순서대로 그래프 목표 후보를 시도해, 출발지에서 실제로 도달 가능한 것을 찾는다
	// (시작점 쪽 견고성은 FindPathFromNearestReachable을 그대로 재사용).
	// 위 FindPathFromNearestReachable과 같은 이유로 "점유 때문이면 기다림" 확인을 제거했다(2026-08-07).
	for (AFactoryNavWaypoint* Candidate : Candidates)
	{
		if (FindPathFromNearestReachable(StartLocation, Candidate, RequestingAgent, OutRoute, /*bIgnoreOccupancy=*/false, FixedStartWaypoint, /*bLogFailure=*/false))
		{
			return true;
		}
	}

	UE_LOG(LogFactoryDispatch, Warning,
		TEXT("[Nav] %s 마커(X=%.0f Y=%.0f) 진입 실패 — 목표 후보 %d개 전부 도달 불가(콘솔 `Atlas.Nav.AuditGraph`로 끊긴 배선 확인)"),
		*RequestingAgent->DisplayName, MarkerLocation.X, MarkerLocation.Y, Candidates.Num());
	return false;
}

bool UFactoryWaypointNavigationSubsystem::FindPath(AFactoryNavWaypoint* Start, AFactoryNavWaypoint* Target, AFactoryAgentBase* RequestingAgent, TArray<AFactoryNavWaypoint*>& OutRoute, bool bIgnoreOccupancy) const
{
	OutRoute.Reset();
	if (!Start || !Target || !RequestingAgent)
	{
		return false;
	}
	if (Start == Target)
	{
		OutRoute.Add(Start);
		return true;
	}

	const EActorType AgentType = RequestingAgent->AgentType;

	// 버그 수정(사용자 지시) — 격자형 웨이포인트에서 총 거리가 동일한 경로가 여러 개 있을 때(예: 아래
	// 5칸+오른쪽 5칸을 어떤 순서로 조합해도 총 거리는 같음) 순수 거리 기준 다익스트라는 그중 아무거나
	// 골라 계단식 지그재그가 나올 수 있다. 탐색 상태를 노드 하나가 아니라 "(노드, 어느 노드에서
	// 왔는지)" 쌍으로 확장해, 직전 이동 방향과 다른 방향으로 꺾일 때만 WaypointTurnPenalty를 더한다 —
	// 방향 전환 횟수가 적은 경로가 더 싸지므로 동점 상황에서 긴 직선 구간을 자연히 선호하게 된다.
	using FPathState = TPair<AFactoryNavWaypoint*, AFactoryNavWaypoint*>; // Key=현재 노드, Value=직전 노드(Start는 nullptr)

	// 버그 수정(사용자 리포트, 2026-07-30) — 턴 1회 비용을 "진입 간선 길이 × 비율"이 아니라 그래프 평균
	// 간선 길이 기준의 상수로 고정한다(경위는 헤더의 AverageEdgeLength 주석 참고). 이제 어느 턴이든 값이
	// 같아서 "방향 전환이 적은 경로"가 실제로 싸게 나온다. 각도 임계값은 그대로 — 배치 오차가 5° 미만이라
	// 15° 임계값이 오검출을 낼 여지가 없음을 사용자가 확인했다.
	const AMSmartFactoryManager* Manager = GetWorld() ? GetWorld()->GetGameState<AMSmartFactoryManager>() : nullptr;
	const float TurnPenaltyRatio = Manager ? Manager->WaypointTurnPenaltyRatio : 1.5f;
	const float StraightAngleToleranceDegrees = Manager ? Manager->WaypointStraightAngleToleranceDegrees : 15.f;
	const float StraightDotThreshold = FMath::Cos(FMath::DegreesToRadians(StraightAngleToleranceDegrees));
	const float TurnPenalty = AverageEdgeLength * TurnPenaltyRatio;
	// 버그 수정(사용자 리포트, 2026-08-07) — 점유 노드는 벽이 아니라 비용이다(경위는 헤더의
	// AMSmartFactoryManager::WaypointOccupiedPenaltyRatio 주석 참고). bIgnoreOccupancy면 0으로 둬서
	// 순수 위상 확인 모드의 의미를 유지한다.
	const float OccupiedPenaltyRatio = Manager ? Manager->WaypointOccupiedPenaltyRatio : 4.f;
	const float OccupiedPenalty = bIgnoreOccupancy ? 0.f : (AverageEdgeLength * OccupiedPenaltyRatio);
	// 정체된 로봇이 쥔 노드는 곧 비워지지 않는다 — 차선 변경 왕복 비용(턴 4회)을 넘기는 큰 값을 매겨
	// 우회를 유도한다(경위는 WaypointStalledOccupiedPenaltyRatio 주석 참고).
	const float StalledPenaltyRatio = Manager ? Manager->WaypointStalledOccupiedPenaltyRatio : 12.f;
	const float StalledOccupiedPenalty = bIgnoreOccupancy ? 0.f : (AverageEdgeLength * StalledPenaltyRatio);

	// 버그 수정(사용자 리포트, 2026-07-30) — 예전엔 시작 상태의 진입 방향이 없어(ArrivedFrom==nullptr) 첫
	// 간선의 턴이 항상 무료였다. 탐색기 입장에서 "정면으로 그대로 출발"과 "뒤로 180° 돌아 출발"이 같은
	// 비용이었다는 뜻이라, 배송로봇(ShouldTurnInPlaceBeforeMoving()==true)이 작업을 마치고 출발할 때마다
	// 뜬금없이 제자리 회전하는 증상의 원인이었다. 로봇의 현재 정면을 가상의 진입 방향으로 넣어 첫 간선도
	// 동일하게 턴 판정을 받게 한다(경로 Route[0]은 "지금 있는 자리" 앵커라 실제 첫 이동이 Route[0]→Route[1]
	// 간선과 일치하므로, 이 판정이 곧 로봇이 실제로 틀어야 하는 각도다).
	const FVector InitialIncomingDir = RequestingAgent->GetActorForwardVector().GetSafeNormal();

	// 성능 수정(v1.0.0 정리, 2026-07-30) — 프론티어를 이진 힙으로 바꾸고 비용을 항목에 직접 담는다.
	// 예전엔 최소 비용 상태를 고르려고 매 팝마다 프론티어 전체를 선형 스캔하면서 원소마다 BestCost(TMap,
	// 키가 TPair<포인터,포인터>) 해시 조회를 했고, 간선 완화마다 AddUnique의 O(F) 스캔이 또 붙었다.
	// 탐색 상태가 노드가 아니라 (노드, 직전 노드) 쌍이라 상태 수가 노드 수(425)가 아니라 간선 수에
	// 비례한다는 점이 원래 주석("노드 수가 적어 힙이 불필요")의 전제 오류였다.
	struct FFrontierEntry
	{
		FPathState State;
		float Cost = 0.f;
	};
	auto IsCheaper = [](const FFrontierEntry& A, const FFrontierEntry& B) { return A.Cost < B.Cost; };

	TMap<FPathState, float> BestCost;
	TMap<FPathState, FPathState> CameFrom;
	TArray<FFrontierEntry> Frontier;

	const FPathState StartState(Start, nullptr);
	BestCost.Add(StartState, 0.f);
	Frontier.HeapPush({ StartState, 0.f }, IsCheaper);

	FPathState TargetState(nullptr, nullptr);
	bool bFoundTarget = false;

	while (Frontier.Num() > 0)
	{
		FFrontierEntry BestEntry;
		Frontier.HeapPop(BestEntry, IsCheaper);

		// 지연 삭제 — 같은 상태가 더 싼 비용으로 다시 들어갔으면 이 항목은 낡은 사본이므로 건너뛴다
		// (AddUnique로 중복을 막던 비용을 없애는 대신 여기서 한 번 걸러낸다).
		const float* RecordedCost = BestCost.Find(BestEntry.State);
		if (!RecordedCost || BestEntry.Cost > *RecordedCost)
		{
			continue;
		}

		const FPathState CurrentState = BestEntry.State;
		AFactoryNavWaypoint* Current = CurrentState.Key;
		AFactoryNavWaypoint* ArrivedFrom = CurrentState.Value;

		if (Current == Target)
		{
			TargetState = CurrentState;
			bFoundTarget = true;
			break;
		}

		const FVector IncomingDir = ArrivedFrom
			? (Current->GetActorLocation() - ArrivedFrom->GetActorLocation()).GetSafeNormal()
			: InitialIncomingDir;

		for (const TObjectPtr<AFactoryNavWaypoint>& NeighborPtr : Current->ConnectedWaypoints)
		{
			AFactoryNavWaypoint* Neighbor = NeighborPtr;
			if (!Neighbor || !Neighbor->IsUsableBy(AgentType))
			{
				continue;
			}
			// 점유 노드는 건너뛰지 않고 아래에서 비용만 더한다 — 우회로가 있으면 자연히 우회하고,
			// 없으면 이 노드를 지나는 경로를 짠 뒤 홉 예약 단계에서 기다린다.
			float NeighborBlockedPenalty = 0.f;
			if (Neighbor->IsOccupied() && !Neighbor->IsOccupiedBy(RequestingAgent))
			{
				const AFactoryAgentBase* Occupant = Neighbor->GetOccupant();
				NeighborBlockedPenalty = (Occupant && Occupant->IsStalledOnGraph()) ? StalledOccupiedPenalty : OccupiedPenalty;
			}
			// 방금 온 노드로 곧장 되돌아가는 이동은 방향 전환 상태 확장으로 더 이상 자동으로 걸러지지
			// 않아(직전엔 비용 비교로 자연히 배제됐음) 명시적으로 제외한다 — 항상 손해인 이동이라 안전.
			if (Neighbor == ArrivedFrom)
			{
				continue;
			}

			const FVector OutgoingDir = (Neighbor->GetActorLocation() - Current->GetActorLocation()).GetSafeNormal();
			// IncomingDir이 0이면(현재 정면을 못 구한 예외 상황) 판정 자체를 건너뛴다 — 예전 동작과 동일.
			const bool bIsTurn = !IncomingDir.IsNearlyZero() && FVector::DotProduct(IncomingDir, OutgoingDir) < StraightDotThreshold;

			const float EdgeDistance = FVector::Dist(Current->GetActorLocation(), Neighbor->GetActorLocation());
			const float EdgeCost = EdgeDistance + (bIsTurn ? TurnPenalty : 0.f) + NeighborBlockedPenalty;
			const float NewCost = BestEntry.Cost + EdgeCost;

			const FPathState NeighborState(Neighbor, Current);
			const float* ExistingCost = BestCost.Find(NeighborState);
			if (!ExistingCost || NewCost < *ExistingCost)
			{
				BestCost.Add(NeighborState, NewCost);
				CameFrom.Add(NeighborState, CurrentState);
				Frontier.HeapPush({ NeighborState, NewCost }, IsCheaper);
			}
		}
	}

	if (!bFoundTarget)
	{
		// 버그 수정(2차) — 실패한 노드마다 도달 가능했던 전체 노드를 비용과 함께 문자열로 join해 한 줄
		// 로그로 남기던 방식이, 혼잡으로 실패가 잦아지는 시점(점유로 막힌 이웃이 많아짐)에 한 프레임
		// 안에서 여러 번 겹쳐 발생하며 대형 문자열 조립+로그 출력 비용으로 에디터가 순간적으로 멈췄다.
		// 그래프가 실제로 끊긴 경우는 도달 노드 수만으로도 이상 신호를 알 수 있어(전체 대비 지나치게
		// 적으면 끊긴 것) 개수만 남긴다.
		// 버그 수정(사용자 리포트, 2026-08-07) — 그 개수만으로도 여전히 과했다. 이 함수는 위 두 함수의
		// 후보 루프가 노드 수만큼(중첩되면 제곱으로) 호출하는데, 그중 개별 후보의 실패는 "다음 후보로
		// 넘어감"이라는 정상 진행이라 경고가 아니다(실측: 한 번의 경로 요청에 수백 줄). 배선이 실제로
		// 끊긴 경우는 이제 AuditGraphConnectivity가 세션 시작 시 노드 단위로 짚어주고, 요청 단위의 최종
		// 실패는 호출부가 한 줄로 남긴다. 여기는 개별 쌍을 파고들 때만 쓰는 Verbose로 낮춘다.
		UE_LOG(LogFactoryDispatch, Verbose, TEXT("[Nav] FindPath 실패 — %s에서 %s까지 경로 없음(도달 가능 상태 %d개)"),
			*Start->GetName(), *Target->GetName(), BestCost.Num());
		return false;
	}

	TArray<AFactoryNavWaypoint*> Reversed;
	FPathState Walker = TargetState;
	Reversed.Add(Walker.Key);
	while (Walker.Key != Start)
	{
		const FPathState* Prev = CameFrom.Find(Walker);
		if (!Prev)
		{
			return false;
		}
		Walker = *Prev;
		Reversed.Add(Walker.Key);
	}

	OutRoute.Reserve(Reversed.Num());
	for (int32 Index = Reversed.Num() - 1; Index >= 0; --Index)
	{
		OutRoute.Add(Reversed[Index]);
	}
	return true;
}
