#include "AtlasRemoteCall.h"

#include "AtlasSubsystem.h"
#include "Engine/World.h"
#include "FactoryAtlas.h"
#include "FGCharacterPlayer.h"
#include "FGPlayerController.h"
#include "FGRecipe.h"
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

void UAtlasRemoteCallObject::Server_ReverseConveyors_Implementation(AFGBuildable* Seed, bool bWholeRun)
{
	AFGCharacterPlayer* Player = GetOwnerPlayerCharacter();
	if (!Player)
	{
		Client_Result(TEXT("The host couldn't reverse that belt."), true);
		return;
	}
	const AtlasHost::FReverseResult Result = AtlasHost::ReverseConveyors(GetWorld(), Player, Seed, bWholeRun);
	UE_LOG(LogFactoryAtlas, Display, TEXT("Reverse for %s: %d belts, %d lifts%s"), *GetNameSafe(GetOwnerPlayerController()), Result.Belts, Result.Lifts,
		Result.Refused.IsEmpty() ? TEXT("") : TEXT(", refused"));
	Client_Result(Result.Describe(), !Result.Refused.IsEmpty() || !Result.LooseFrom.IsEmpty() || Result.Misplaced > 0);
}

void UAtlasRemoteCallObject::Server_SetRecipe_Implementation(const TArray<AFGBuildable*>& Machines, TSubclassOf<UFGRecipe> Recipe)
{
	AFGCharacterPlayer* Player = GetOwnerPlayerCharacter();
	if (!Player || !Recipe || Machines.IsEmpty() || Machines.Num() > MaxPerRequest)
	{
		Client_Result(TEXT("The host couldn't change that recipe."), true);
		return;
	}
	const AtlasHost::FRecipeResult Result = AtlasHost::SetRecipes(Player, Machines, Recipe.Get());
	UE_LOG(LogFactoryAtlas, Display, TEXT("Recipe for %s: %d set to %s, %d already ran it, %d refused"), *GetNameSafe(GetOwnerPlayerController()),
		Result.Changed, *Recipe->GetName(), Result.Already, Result.Failed);
	Client_Result(Result.Describe(Recipe.Get()), Result.Changed == 0 && Result.Already == 0);
}

void UAtlasRemoteCallObject::Server_SetClock_Implementation(AFGBuildable* Machine, float Potential)
{
	if (!GetOwnerPlayerCharacter() || !FMath::IsFinite(Potential) || !AtlasHost::SetMachineClock(Machine, Potential))
	{
		Client_Result(TEXT("The host couldn't change that clock speed."), true);
	}
}

void UAtlasRemoteCallObject::Server_SetPaused_Implementation(AFGBuildable* Machine, bool bPaused)
{
	if (!GetOwnerPlayerCharacter() || !AtlasHost::SetMachinePaused(Machine, bPaused))
	{
		Client_Result(bPaused ? TEXT("The host couldn't pause that.") : TEXT("The host couldn't resume that."), true);
	}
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

void UAtlasRemoteCallObject::Server_RequestMap_Implementation(bool bRefresh)
{
	UWorld* World = GetWorld();
	UAtlasSubsystem* Atlas = World ? World->GetSubsystem<UAtlasSubsystem>() : nullptr;
	if (Atlas && GetOwnerPlayerController())
	{
		Atlas->AddMirrorClient(this, bRefresh);
	}
}

namespace
{
	UAtlasSubsystem* ClientAtlas(const UObject* Rco)
	{
		UWorld* World = Rco->GetWorld();
		return World ? World->GetSubsystem<UAtlasSubsystem>() : nullptr;
	}
}

void UAtlasRemoteCallObject::Client_MapTypes_Implementation(int32 First, const TArray<FString>& Paths)
{
	if (UAtlasSubsystem* Atlas = ClientAtlas(this))
	{
		Atlas->OnMirrorTypes(First, Paths);
	}
}

void UAtlasRemoteCallObject::Client_MapPaints_Implementation(int32 First, const TArray<FColor>& Colors)
{
	if (UAtlasSubsystem* Atlas = ClientAtlas(this))
	{
		Atlas->OnMirrorPaints(First, Colors);
	}
}

void UAtlasRemoteCallObject::Client_MapPatterns_Implementation(const TArray<FAtlasMirrorPattern>& Patterns)
{
	if (UAtlasSubsystem* Atlas = ClientAtlas(this))
	{
		Atlas->OnMirrorPatterns(Patterns);
	}
}

void UAtlasRemoteCallObject::Client_MapBegin_Implementation(int32 Serial, const TArray<int32>& Counts)
{
	if (UAtlasSubsystem* Atlas = ClientAtlas(this))
	{
		Atlas->OnMirrorBegin(Serial, Counts);
	}
}

void UAtlasRemoteCallObject::Client_MapChunk_Implementation(int32 Serial, const TArray<uint8>& Data, int32 Count)
{
	if (UAtlasSubsystem* Atlas = ClientAtlas(this))
	{
		Atlas->OnMirrorChunk(Serial, Data, Count);
	}
}

void UAtlasRemoteCallObject::Client_MapEnd_Implementation(int32 Serial)
{
	if (UAtlasSubsystem* Atlas = ClientAtlas(this))
	{
		Atlas->OnMirrorEnd(Serial);
	}
}

void UAtlasRemoteCallObject::Client_MapOps_Implementation(const TArray<uint8>& Data, int32 Count, const TArray<FIntPoint>& Counts)
{
	if (UAtlasSubsystem* Atlas = ClientAtlas(this))
	{
		Atlas->OnMirrorOps(Data, Count, Counts);
	}
}
