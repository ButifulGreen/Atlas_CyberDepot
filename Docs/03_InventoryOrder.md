# 3. 입출고 운영 루프

> Atlas_CyberDepot 아키텍처 설계안 v5 — §3. 구현 6단계(배정/디스패치)와 함께 진행.

### `UInventoryOrderSubsystem` (UWorldSubsystem)
- 멤버: `TMap<EItemType, FStockLineState> StockLines` (6단계 신규 — `OnWorldBeginPlay`가 서버 권한에서 `EItemType` 전 종류를 기본값으로 채워 넣는다. 이 초기화가 없으면 `TryPlaceBatchOrder`가 항상 실패하던 누락이었음)
  - `FDateTime LastOrderTimestamp`(private, 런타임 상태 — 쿨다운 기준값 `ReorderCooldownSeconds`는 아래 이유로 `AMSmartFactoryManager`로 이전됨)
  - `TMap<EItemType, int32> PendingInboundQuantities`(버그 수정, 대기열 신설 — Quantity>1 주문 중 입고 트레이가 점유돼 즉시 못 올린 나머지 수량을 품목별로 누적)
- 함수
  - `bool TryPlaceBatchOrder(int32 QuantityA, int32 QuantityB, int32 QuantityC)` (`EOrderRequestType::InboundBatch` — `UVendorOrderListWidget`의 인바운드 주문 패널 전용, 8단계에서 전용 플레이어 개념이 없어져 `AFactoryPlayerController::SubmitKioskOrder` 경유로 누구나 호출 가능. A/B/C 수량을 한 번에 제출해 쿨다운 체크를 합산 1회만 수행한다(품목별로 개별 호출하면 첫 성공이 쿨다운 타임스탬프를 즉시 갱신해 나머지가 곧바로 쿨다운에 걸려 실패하는 문제가 있어 이렇게 설계). 쿨다운(`AMSmartFactoryManager::ReorderCooldownSeconds`) 체크 1회를 먼저 통과시킨 뒤, 유효한(수량>0이고 재고 잠금 안 걸린) 품목만 `PendingInboundQuantities`에 반영한다. 셋 다 무효면(수량 0 이하이거나 전부 잠김) 쿨다운 갱신 없이 실패. **(2026-07-24) 자금 체크/차감 로직은 삭제됨** — 멀티플레이가 아닌 AI 학습 데이터 시뮬레이터로 목적 재정의된 이후 정산 시스템 자체가 불필요하다는 판단(사용자 지시, `Docs/14_OpenIssues.md` 참고). **(2026-07-25) 단일 품목 경로였던 `TryPlaceOrder`/`EOrderRequestType::Inbound`는 실물 키오스크/MQTT 경로 전용이었는데, 그 경로 자체가 폐기되며 함께 삭제됨** — 이제 인바운드 주문은 이 배치 함수 하나뿐)
  - `bool TryPlaceItemOnInboundTray(UWorld*, EItemType) -> bool`(private — 5단계 후속, `DebugForcePlaceOrder`/`TryDrainInboundBacklog` 공용. `AHorizontalTray::BoundItemType`이 일치하는 Inbound 트레이가 비어있으면 `ALogisticsItemSpawner::TryAcquireItem`으로 풀에서 물품을 꺼내 `OnItemSpawnedAtStart` 호출 후 true. 점유 중이면 아무것도 안 하고 false. 물품을 실제로 올린 직후, 같은 `ItemType`의 선반을 찾아 `UOutboundDispatchSubsystem::EnqueueInboundWork(ItemType, Tray, Shelf)`를 호출해 트레이→선반 이동 작업(아틀라스 배정 2건 + 배송로봇 트립 1건)을 생성한다 — `07_TaskAssignment.md` 참고)
  - `void TryDrainInboundBacklog(UWorld*, EItemType)`(private, 버그 수정·대기열 신설 — `PendingInboundQuantities`에 이 품목의 대기가 있으면 `TryPlaceItemOnInboundTray` 1회 시도, 성공 시 카운트 차감)
  - `void OnInboundTrayCleared(EItemType ItemType)`(버그 수정, 대기열 신설 — `AFactoryAtlasRobot::TransferItem`이 Inbound 트레이에서 물품을 집어가 트레이가 빈 직후 호출해 `TryDrainInboundBacklog`로 이어받는다. 이전엔 Quantity>1의 나머지가 아예 소실되지 않고 유령처럼 "유효 처리됐지만 안 올라간" 상태로 남았음)
  - `void OnInboundArrived(EItemType ItemType, int32 Quantity)` (2026-07-24 배선 완료 — `AFactoryAtlasRobot::TransferItem`이 선반에 `ConfirmInbound`로 물품을 확정 적재한 직후 `Quantity=1`로 호출. `CurrentStock`을 증가시키고 `MaxCapacity` 도달 시 `bIsLineLocked=true` + `Code:004` 이상징후 발행)
  - `void OnOutboundRemoved(EItemType ItemType, int32 Quantity)` (2026-07-24 신규 — `AFactoryAtlasRobot::TransferItem`이 선반에서 `ConfirmOutboundRemoved`로 물품을 확정 인출(외부업체 출고)한 직후 `Quantity=1`로 호출. `OnInboundArrived`와 대칭되는 감소 지점 — 이게 없으면 `CurrentStock`이 한쪽으로만 누적돼 출고로 실제 재고가 줄어도 잠금이 영구히 안 풀림)
  - `bool IsLineLocked(EItemType ItemType) const` (`Code:004` 선반 포화 시 true)
  - `int32 GetRemainingOrderableQuantity(EItemType ItemType) const` (2026-07-24 신규, `BlueprintCallable` — 인바운드 주문 UI의 수량 증가 버튼용. `MaxCapacity - CurrentStock`(0 미만 없음)만 알려주고, UI가 이미 다이얼로 선택해둔 수량까지 반영한 최종 허용치 계산은 위젯(BP) 몫)
  - `float GetRemainingCooldownSeconds() const` (Docs 이탈, 승인됨 — UI에서 재주문 가능 시점 표시용, 이미 가능하면 0. `AMSmartFactoryManager::ReorderCooldownSeconds`를 기준값으로 조회)
  - `FOnLineLockChanged OnLineLockChanged`

> **Docs 이탈, 승인됨(구조 변경)** — `ReorderCooldownSeconds`(및 `UDeliveryOrderSubsystem`의 `VendorNames`/`MinOrderIntervalSeconds`/`MaxOrderIntervalSeconds`/`MinQuantityPerItem`/`MaxQuantityPerItem`)는 원래 각 `UWorldSubsystem`에 `EditAnywhere`로 있었으나 **`AMSmartFactoryManager`(AGameStateBase)로 전부 이전**했다. 엔진의 서브시스템 인스턴스화 방식상(`SubsystemCollection.cpp`) 상속 계층의 concrete 클래스마다(네이티브 + BP 서브클래스 각각) 별도 인스턴스가 생성되고, 게임 코드가 호출하는 `GetSubsystem<T>()`는 항상 네이티브 인스턴스만 반환한다 — 즉 `UWorldSubsystem`을 `Blueprintable`로 만들어 BP 서브클래스에서 값을 바꿔도 실제 게임에는 절대 반영되지 않는다(플레이테스트로 실제 확인됨: BP에서 `ReorderCooldownSeconds`를 정확히 설정해도 항상 기본값으로 동작). `AGameStateBase`는 BP 서브클래스가 그대로 유일한 인스턴스로 스폰되므로 확실히 동작한다. 아래 `UDeliveryOrderSubsystem`/`AMSmartFactoryManager` 섹션에 반영. (2026-07-24) 같은 이유로 함께 이전됐던 `ItemPriceTable`/`GetUnitPrice`/`GetSellPrice`/`SharedFunds`/`TryAdjustFunds`는 정산 시스템 자체가 삭제되며 함께 삭제됨 — 아래 참고.

### `FStockLineState` (USTRUCT)
- `EItemType ItemType`, `int32 CurrentStock`, `int32 MaxCapacity`, `bool bIsLineLocked`
- (5단계 후속 — 트레이 식별용이던 `FName BoundInboundLineID`는 미사용 상태로 죽어있어 제거. 대신 `AHorizontalTray`가 `AStorageShelf::BoundItemType`과 동일한 패턴으로 `EItemType BoundItemType`을 직접 들고 있어, `GetAllActorsOfClass` + 타입 비교로 찾는다)

### `UDeliveryOrderSubsystem` (UWorldSubsystem)
> (2026-07-24) 예약 수락 큐(`AcceptedOrderQueue`/`MaxAcceptedOrderQueueSize`/`FAcceptedOrderDisplay`)는 도입 직후 사용자 판단으로 폐기됨 — "예약 중" 리스트를 따로 보여줄 필요 없이, 업체별 수락 버튼 자체가 `bAvailable`(아래 `FVendorOrderDisplay`)로 이미 "지금 처리 중"을 표현할 수 있어 불필요한 기능이었다는 판단. 여러 업체 주문은 큐 없이 그냥 병렬로 동시에 진행된다(업체당 최대 1건 Accepted라는 제약은 유지 — 그 이상 쌓일 수가 없어 애초에 큐가 필요하지 않았다).
- 멤버: `TArray<FDeliveryOrder> ActiveOrders`, `float OrderRefreshIntervalSeconds`
  - `TArray<FTimerHandle> VendorTimers`(private — 업체별 독립 타이머, `AMSmartFactoryManager::VendorNames`와 인덱스로 매칭. `VendorNames`/`MinOrderIntervalSeconds`/`MaxOrderIntervalSeconds`/`MinQuantityPerItem`/`MaxQuantityPerItem`은 위 구조 변경으로 `AMSmartFactoryManager`로 이전됨)
- 함수
  - ~~`void RefreshOrderList()`~~ **(2026-07-30 삭제, v1.0.0 정리)** — 업체별 랜덤 타이머(`GenerateRandomVendorOrder`) 도입 이후 이 함수를 호출하는 곳이 C++/BP 어디에도 없어, 주문 만료 판정이 실제로는 한 번도 수행되지 않았다. 함께 사문화돼 있던 `OnOrderExpired`/`FOnDeliveryResult`/`EOrderStatus::Expired`도 같이 삭제.
  - `bool TryPlaceTestOrder(EItemType ItemType, int32 Quantity)` (Docs에 없는 구현값 — 6단계 사이클 테스트용, `BlueprintCallable`. 지정한 품목/수량으로 `FDeliveryOrder`를 즉석 생성해 `ActiveOrders`에 추가한 뒤 바로 `TryAcceptOrder`까지 호출한다. **v1.0.0 정리(2026-07-30) 시점에도 레벨 블루프린트가 실제로 호출 중이라 유지** — C++만 grep하면 호출부가 없어 보이지만 `Content/Atlas_CyberDepot.umap`이 참조한다)
  - `bool TryAcceptOrder(const FGuid& OrderID)` — 수락하면 `Status=Accepted` + `StopVendorTimer`(이 업체는 완료/취소될 때까지 새 랜덤 주문 생성 안 함) 후 **항상 즉시** `DispatchOrder`(`UOutboundDispatchSubsystem::DecomposeOrder` 호출)로 로봇 배차를 시작한다. `BroadcastVendorOrderDisplays` 갱신
  - `bool TryCancelOrder(const FGuid& OrderID)` (8단계 — `Status == Accepted`이고 `UOutboundDispatchSubsystem::TryCancelAssignmentsForOrder`가 성공(아직 로봇 미배정)할 때만 `Status`를 `Cancelled`로 전환 + `RestartVendorTimer`로 그 업체를 다시 풀어줌)
  - `void MarkOrderCompleted(const FGuid& OrderID)` (버그 수정(사용자 지시, 2026-07-24) 신규 — `UOutboundDispatchSubsystem`이 이 주문에서 파생된 작업을 전부 끝내면 호출. `Status==Accepted`일 때만 처리: `ActiveOrders`에서 완전히 삭제(더 이상 `Completed` 상태로 목록에 남지 않음) → `RestartVendorTimer`로 그 업체 타이머 재가동)
  - `void GenerateRandomVendorOrder(int32 VendorIndex)` / `void ScheduleNextVendorOrder(int32 VendorIndex)`(Docs 이탈, 승인됨, private — 타이머 만료 시 A/B/C 랜덤 수량으로 그 업체의 `FDeliveryOrder`를 새로 생성해 교체, 표시 사본 갱신 후 다음 랜덤 간격으로 재예약. `OnWorldBeginPlay`가 업체마다 최초 1회 예약. `TryAcceptOrder`가 수락 즉시 해당 업체 타이머를 멈추므로 이 함수가 `Status==Accepted`인 업체에 대해 불릴 일은 정상 경로에선 없지만, 방어적으로 `Existing->Status == Accepted`면 스킵하는 가드는 유지)
  - `void BroadcastVendorOrderDisplays()`(private — `AMSmartFactoryManager::UpdateVendorOrderDisplays(ActiveOrders)` 호출)
  - `int32 FindVendorIndex(FName VendorName) const` / `void StopVendorTimer(FName VendorName)` / `void RestartVendorTimer(FName VendorName)`(private, 2026-07-24 신규 — `VendorName`으로 `AMSmartFactoryManager::VendorNames`에서 인덱스를 찾아 그 업체의 `VendorTimers` 항목을 멈추거나 `ScheduleNextVendorOrder`로 재예약)
  - `void DispatchOrder(FDeliveryOrder& Order)`(private, 2026-07-24 신규 — `DecomposeOrder` 호출+로그를 감싼 헬퍼)
  - ~~`FOnDeliveryResult OnDeliveryResult`~~ **(2026-07-30 삭제, v1.0.0 정리)** — 브로드캐스트만 2곳에서 하고 구독자가 하나도 없었다.

### `FDeliveryOrder` (USTRUCT)
- `FGuid OrderID`, `TMap<EItemType, int32> RequestedQuantities`, `FDateTime Deadline`, `EOrderStatus Status`
- `FName VendorName`(Docs 이탈, 승인됨 — 외부업체 랜덤 주문 시스템, 어느 업체의 요청인지 식별)

### `FVendorOrderDisplay` (USTRUCT, Docs 이탈, 승인됨)
`UDeliveryOrderSubsystem::ActiveOrders`(서버 전용, `UWorldSubsystem`이라 `DOREPLIFETIME` 불가)의 리플리케이트 표시 전용 사본 — `AMSmartFactoryManager::VendorOrderDisplays`에 저장된다. 게임 로직(배차 등)은 계속 `ActiveOrders`를 참조하고, 이 구조체는 UI 렌더링에만 쓰인다.
- `FName VendorName`, `FGuid OrderID`, `int32 QtyA/QtyB/QtyC`, `bool bAvailable`(`Status == Available`일 때만 true — false면 UI가 0/0/0으로 그린다. `RequestedQuantities` 원본은 수락 후에도 안 지워짐). (2026-07-24) 이 값이 곧 "그 업체가 지금 주문 처리 중"인지도 함께 나타낸다 — BP는 `bAvailable==false`일 때 수락 버튼 텍스트를 "주문처리중"으로 바꾸고 비활성화하면 된다(`Docs/09_Visualization.md` 참고, 별도 큐 UI 불필요)

### `EOrderStatus` (enum)
- `Available`, `Accepted`, `Completed`, `Cancelled`(8단계 추가 — 예약됐지만 아직 로봇 미배정 상태에서 취소된 주문)
- ~~`Expired`~~ **(2026-07-30 삭제, v1.0.0 정리)** — 이 값으로 전환하던 유일한 경로가 `RefreshOrderList()`였는데 그 함수가 호출되지 않아, 실제로는 어떤 주문도 이 상태가 된 적이 없다. `FDeliveryOrder::Deadline`도 이제 `TryPlaceTestOrder`가 채우기만 하고 읽는 곳이 없다(필드 자체는 유지 — 차량 연계 등 후속 기능에서 다시 쓸 여지가 있어서).

### `AMSmartFactoryManager` (AGameStateBase)
> (2026-07-24) `ReputationScore`/`AdjustReputation`에 이어 `SharedFunds`/`TryAdjustFunds`/`GetUnitPrice`/`GetSellPrice`/`ItemPriceTable`(및 `FItemTypeDefinition::UnitPrice`/`SellPrice` 행 필드)도 전부 삭제됨 — "AI 학습 데이터 시뮬레이터"로 목적 재정의(`Docs/14_OpenIssues.md` 참고)된 이후 멀티플레이 경제 시스템(평판·정산) 자체가 프로젝트 목적과 무관해져 사용자 지시로 제거. `TryPlaceBatchOrder`/`TryAcceptOrder`는 이제 자금 체크/차감·수익 지급 없이 쿨다운/재고 잠금 통과 여부만으로 성공/실패를 정한다.
- 멤버
  - `TArray<FVendorOrderDisplay> VendorOrderDisplays`(Docs 이탈, 승인됨 — `ReplicatedUsing = OnRep_VendorOrderDisplays`. `UDeliveryOrderSubsystem`의 표시 전용 사본)
  - `FOnVendorOrdersUpdated OnVendorOrdersUpdated`(Docs 이탈, 승인됨 — `UVendorOrderListWidget`이 구독하는 순수 C++ 멀티캐스트 델리게이트, 서버/클라이언트 양쪽에서 `VendorOrderDisplays` 갱신 시 발생)
  - `float ReorderCooldownSeconds = 5.f`(Docs 이탈, 승인됨 — `UInventoryOrderSubsystem`에서 이전. 전역 단일 재주문 쿨다운. 품목과 무관하게 마지막 주문 이후 이 시간이 지나야 다음 주문이 가능하다. "물류센터에 들어오는 차량과 연계"할 예정인 이전까지의 임시 제약 — `14_OpenIssues.md` 참고. 값 자체는 2026-07-22 기준 UI 피드백(이펙트/카운트다운) 붙이기 전까지 테스트 편의를 위한 임시 5초)
  - `TArray<FName> VendorNames`(Docs 이탈, 승인됨 — `UDeliveryOrderSubsystem`에서 이전. 외부업체 랜덤 주문 시스템, 기본 5개 placeholder, 배열 크기가 곧 업체 수)
  - `float MinOrderIntervalSeconds` / `MaxOrderIntervalSeconds`(Docs 이탈, 승인됨 — `UDeliveryOrderSubsystem`에서 이전. 업체마다 독립적으로 다음 주문까지 대기하는 랜덤 간격 범위)
  - `int32 MinQuantityPerItem` / `MaxQuantityPerItem`(Docs 이탈, 승인됨 — `UDeliveryOrderSubsystem`에서 이전. 한 번 생성될 때 A/B/C 품목당 랜덤 수량 범위. 0 포함 허용)
- 함수
  - `void UpdateVendorOrderDisplays(const TArray<FDeliveryOrder>& ActiveOrders)`(Docs 이탈, 승인됨 — `UDeliveryOrderSubsystem`이 주문 생성/수락/취소/만료마다 호출. 서버 자신에게는 `OnRep`이 자동 호출되지 않아 `HasAuthority()`면 `OnRep_VendorOrderDisplays()`를 직접 호출한다 — `SetState`/`OnRep_CurrentState`와 동일 패턴)
  - `void RequestMaintenance(AFactoryAgentBase* Agent, ERepairType RepairType)` (Broken은 즉시 최우선으로 `FindNearestAvailableNPC` 호출; 단 해당 로봇의 `URepairProgressComponent`에 AI NPC가 이미 배정된 경우 추가 AI NPC 배정 없음. PendingMaintenance는 대기 공간 도착 후 `OnAgentBecameIdle` 경유로만 호출)
  - `void OnAgentBecameIdle(AFactoryAgentBase* Agent)` (대기 공간 도착 시 호출, `IsMaintenanceDue()` 체크)
  - `void OnRepairCompleted(AFactoryAgentBase* Agent)` (FullRepair 완료 후 각 `AIdleWaitingZone`의 `ShouldDispatchNPCForMaintenance()` 재평가 트리거; 조건 충족 시 즉시 배치 정비 발동)
  - `AFactoryNPCHuman* FindNearestAvailableNPC(const FVector& Location) const` (`UnderRepair` 상태이거나 **플레이어가 빙의 중인 NPC**(`Cast<APlayerController>(NPC->GetController())`)는 후보에서 제외한다 — 8단계 멀티플레이어 정교화 항목이었으나 8단계 구현 시 누락됐던 것을 2026-07-22 실기 버그 리포트로 확인 후 추가. 없으면 빙의 중인 NPC가 본인도 모르게 다른 로봇 정비 인원으로 배정될 수 있었다)
  - `int32 AllocateNextAgentDisplayNumber(EActorType ActorType)`(사용자 지시, 신규 — `AFactoryAgentBase::DisplayName`용 타입별 일련번호 발급, `Docs/04_Agent_AI.md` 참고. 카운터(`TMap<EActorType, int32> AgentDisplayNameCounters`, private)를 정적/전역 변수 대신 여기 두는 이유 — 서버 권위 인스턴스가 확실히 하나뿐인 자리에 둬야 같은 프로세스에서 도는 여러 PIE 인스턴스끼리 카운터가 새지 않는다)

> **선반 포화(돌발 이벤트) 처리**: 입고 물품의 전용 선반(`AStorageShelf`)이 가득 차면 해당 입고 트레이는 의도적으로 정지된 채 유지된다(데드락이 아니라 설계된 이상 상황). 해소 수단은 두 가지뿐이다 — ① 플레이어가 해당 품목 비중이 큰 외부 출고 주문을 수락해 재고를 비우거나, ② 향후 추가 예정인 폐기 처리(가칭 `ADiscardZone` + 전용 트레이, 세부 설계 미정)로 직접 비운다. 발생/해소 시점은 `Code:004` 이벤트로 기록되어 "재고 적체 패턴" 분석 데이터가 된다.
