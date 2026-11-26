#include "AtlasRemoteCall.h"

#include "AtlasSubsystem.h"
#include "Engine/World.h"
#include "FactoryAtlas.h"
#include "FGCharacterPlayer.h"
#include "FGPlayerController.h"
#include "Net/UnrealNetwork.h"

namespace
{
	// A client can't send more than this in one go; a bigger pick is cut short rather than flooding the host.
	constexpr int32 MaxPerRequest = 5000;
}

void UAtlasRemoteCallObject::GetLifetimeReplicatedProps(TArray<FLifetimeProperty>& OutLifetimeProps) const
{
	Super::GetLifetimeReplicatedProps(OutLifetimeProps);
	DOREPLIFETIME(UAtlasRemoteCallObject, mForceNetField_UAtlasRemoteCallObject);
}

void UAtlasRemoteCallObject::Server_Dismantle_Implementation(const TArray<AFGBuildable*>& Actors, const TArray<FAtlasLightweightPick>& Lightweights)
{
	AFGCharacterPlayer* Player = GetOwnerPlayerCharacter();
	if (!Player || Actors.Num() + Lightweights.Num() > MaxPerRequest)
	{
		Client_Result(TEXT("The host couldn't dismantle that."), true);
		return;
	}
	const AtlasHost::FDismantleResult Result = AtlasHost::Dismantle(GetWorld(), Player, Actors, Lightweights);
	UE_LOG(LogFactoryAtlas, Display, TEXT("Dismantle for %s: %d dismantled, %d refused"), *GetNameSafe(GetOwnerPlayerController()), Result.Done, Result.Refused);
	Client_Result(Result.Describe(), Result.Done == 0);
}

void UAtlasRemoteCallObject::Server_BuildWires_Implementation(const TArray<FAtlasWirePair>& Wires, bool bChain)
{
	AFGCharacterPlayer* Player = GetOwnerPlayerCharacter();
	if (!Player || Wires.IsEmpty() || Wires.Num() > MaxPerRequest)
	{
		Client_Result(TEXT("The host couldn't build that power line."), true);
		return;
	}
	const AtlasHost::FWireResult Result = AtlasHost::BuildWires(GetWorld(), Player, Wires);
	UE_LOG(LogFactoryAtlas, Display, TEXT("Wires for %s: %d built, %d skipped"), *GetNameSafe(GetOwnerPlayerController()), Result.Built, Result.Skipped);
	if (bChain && Result.Built == Wires.Num())
	{
		return; // The wire tool already said so when it asked
	}
	Client_Result(bChain && !Result.FirstReason.IsEmpty() ? Result.FirstReason.ToString() : Result.Describe(Wires.Num()), Result.Built == 0);
}

void UAtlasRemoteCallObject::Client_Result_Implementation(const FString& Text, bool bError)
{
	if (UWorld* World = GetWorld())
	{
		if (UAtlasSubsystem* Atlas = World->GetSubsystem<UAtlasSubsystem>())
		{
			Atlas->OnHostResult(Text, bError);
		}
	}
}
