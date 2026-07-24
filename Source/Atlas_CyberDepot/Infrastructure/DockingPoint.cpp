// Copyright Epic Games, Inc. All Rights Reserved.

#include "Infrastructure/DockingPoint.h"
#include "Net/UnrealNetwork.h"

ADockingPoint::ADockingPoint()
{
	PrimaryActorTick.bCanEverTick = false;
	bReplicates = true;
}

void ADockingPoint::GetLifetimeReplicatedProps(TArray<FLifetimeProperty>& OutLifetimeProps) const
{
	Super::GetLifetimeReplicatedProps(OutLifetimeProps);

	DOREPLIFETIME(ADockingPoint, bOccupied);
	DOREPLIFETIME(ADockingPoint, OccupyingAgent);
}
