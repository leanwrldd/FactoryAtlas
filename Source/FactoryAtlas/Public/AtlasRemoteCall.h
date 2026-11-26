#pragma once

// Map tools for multiplayer clients. A client has no authority, so it can't dismantle or build anything itself: it
// picks on its own map and asks the host, which checks the request again and does the work with the client's own
// inventory, as the build gun's server half does. The host's answer comes back as a toast.
//
// The work itself is in free functions (AtlasHost) rather than on the map subsystem, which a dedicated server doesn't
// have. Single player and the host call them directly.

#include "CoreMinimal.h"
#include "FGRemoteCallObject.h"
#include "ItemAmount.h"
#include "AtlasRemoteCall.generated.h"

class AFGBuildable;
class AFGBuildableWire;
class AFGCharacterPlayer;
class UFGCircuitConnectionComponent;
class UFGInventoryComponent;

/** A foundation or wall to dismantle: lightweight buildables have no actor to send, so it goes by class and index. */
USTRUCT()
struct FAtlasLightweightPick
{
	GENERATED_BODY()

	UPROPERTY()
	TSubclassOf<AFGBuildable> Class;

	UPROPERTY()
	int32 Index = INDEX_NONE;

	/** Where the picker saw it. An index the host has since given to another instance won't match. */
	UPROPERTY()
	FVector Location = FVector::ZeroVector;
};

/** A power line to build between two connections. */
USTRUCT()
struct FAtlasWirePair
{
	GENERATED_BODY()

	UPROPERTY()
	TObjectPtr<UFGCircuitConnectionComponent> From;

	UPROPERTY()
	TObjectPtr<UFGCircuitConnectionComponent> To;
};

UCLASS(NotBlueprintable)
class FACTORYATLAS_API UAtlasRemoteCallObject : public UFGRemoteCallObject
{
	GENERATED_BODY()
public:
	virtual void GetLifetimeReplicatedProps(TArray<FLifetimeProperty>& OutLifetimeProps) const override;

	UFUNCTION(Server, Reliable)
	void Server_Dismantle(const TArray<AFGBuildable*>& Actors, const TArray<FAtlasLightweightPick>& Lightweights);

	/** bChain: one wire from the wire tool, which answers quietly when it works. Otherwise a connect-mode plan. */
	UFUNCTION(Server, Reliable)
	void Server_BuildWires(const TArray<FAtlasWirePair>& Wires, bool bChain);

	UFUNCTION(Client, Reliable)
	void Client_Result(const FString& Text, bool bError);

private:
	/** An RCO needs one replicated property, or it is never set up for replication. */
	UPROPERTY(Replicated)
	bool mForceNetField_UAtlasRemoteCallObject = false;
};

namespace AtlasHost
{
	struct FDismantleResult
	{
		int32 Done = 0;
		int32 Refused = 0;
		FText FirstReason;
		bool bOverflow = false; // Some of the refund didn't fit and went into a crate
		FString Describe() const;
	};

	/** Dismantles what was picked as the build gun does, refunding into Player's inventory. Authority only. */
	FDismantleResult Dismantle(UWorld* World, AFGCharacterPlayer* Player, const TArray<AFGBuildable*>& Actors, const TArray<FAtlasLightweightPick>& Lightweights);

	struct FWireResult
	{
		int32 Built = 0;
		int32 Skipped = 0;
		float Metres = 0.f;
		bool bShort = false;       // Ran out of materials before the end
		bool bNoRecipe = false;    // No power line unlocked
		FText FirstReason;         // Why the first skipped one was skipped
		TArray<AFGBuildableWire*> Wires;
		FString Describe(int32 Asked) const;
	};

	/**
	 * Builds a power line between each pair, in order, paid from Player's inventory and the Dimensional Depot. Each pair is
	 * checked again here: free slots, a kind of connection a wire may join, the reach. Authority only.
	 */
	FWireResult BuildWires(UWorld* World, AFGCharacterPlayer* Player, const TArray<FAtlasWirePair>& Wires);

	/** Whether the inventory and the Dimensional Depot together hold Cost. */
	bool CanPay(UWorld* World, const UFGInventoryComponent* Inventory, const TArray<FItemAmount>& Cost);

	/** Takes Cost from the inventory first, then the depot. False when not all of it was there. */
	bool Pay(UWorld* World, UFGInventoryComponent* Inventory, const TArray<FItemAmount>& Cost);
}
