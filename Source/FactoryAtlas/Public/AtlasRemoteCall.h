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
class AFGBuildableConveyorBase;
class AFGBuildableWire;
class AFGCharacterPlayer;
class UFGCircuitConnectionComponent;
class UFGInventoryComponent;
class UFGRecipe;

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

/** One cell of the host's pattern atlas: which pattern, at which quarter turn. */
USTRUCT()
struct FAtlasMirrorPattern
{
	GENERATED_BODY()

	UPROPERTY()
	FString Desc;

	UPROPERTY()
	uint8 Turns = 0;

	UPROPERTY()
	int32 Cell = 0;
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

	/** Turns round the belt or lift, or with bWholeRun every belt and lift joined to it end to end. The host traces the run itself. */
	UFUNCTION(Server, Reliable)
	void Server_ReverseConveyors(AFGBuildable* Seed, bool bWholeRun);

	/** Sets each machine to Recipe, handing its old items to the asking player, as the machine's own screen does. */
	UFUNCTION(Server, Reliable)
	void Server_SetRecipe(const TArray<AFGBuildable*>& Machines, TSubclassOf<UFGRecipe> Recipe);

	/** Clock speed and pause answer only when refused; the panel already shows the change. */
	UFUNCTION(Server, Reliable)
	void Server_SetClock(AFGBuildable* Machine, float Potential);

	UFUNCTION(Server, Reliable)
	void Server_SetPaused(AFGBuildable* Machine, bool bPaused);

	UFUNCTION(Client, Reliable)
	void Client_Result(const FString& Text, bool bError);

	// Map sync: the game only sends a client the buildings near its player, so the host sends its own map records
	// (AtlasMirror.cpp). A dedicated server has no map, so it never answers and the client keeps drawing its own.

	/** bRefresh: the client wants a fresh copy, since repaints raise no event and the copy's paint goes stale. */
	UFUNCTION(Server, Reliable)
	void Server_RequestMap(bool bRefresh);

	UFUNCTION(Client, Reliable)
	void Client_MapTypes(int32 First, const TArray<FString>& Paths);

	UFUNCTION(Client, Reliable)
	void Client_MapPaints(int32 First, const TArray<FColor>& Colors);

	UFUNCTION(Client, Reliable)
	void Client_MapPatterns(const TArray<FAtlasMirrorPattern>& Patterns);

	/** A copy of the host's map follows, in chunks. Counts: buildings of each host type. */
	UFUNCTION(Client, Reliable)
	void Client_MapBegin(int32 Serial, const TArray<int32>& Counts);

	UFUNCTION(Client, Reliable)
	void Client_MapChunk(int32 Serial, const TArray<uint8>& Data, int32 Count);

	UFUNCTION(Client, Reliable)
	void Client_MapEnd(int32 Serial);

	/** Changes to the host's map. Counts: (host type, buildings) for each count that changed. */
	UFUNCTION(Client, Reliable)
	void Client_MapOps(const TArray<uint8>& Data, int32 Count, const TArray<FIntPoint>& Counts);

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

	/** The most belts, lifts, splitters and mergers one reverse takes. */
	constexpr int32 MaxReverseRun = 1000;

	struct FReverseResult
	{
		int32 Belts = 0;
		int32 Lifts = 0;
		int32 Swapped = 0;            // Splitters and mergers turned round in place
		int32 SettingsLost = 0;       // Of those, smart or programmable splitters and priority mergers, whose settings don't carry over
		FString CostText;             // Unused since splitters and mergers stopped being swapped; always empty
		int32 Misplaced = 0;          // Rebuilt, but a port didn't land where the old one was
		TArray<FString> LooseFrom;    // What the run's ends were on and had to let go of
		bool bItemsReturned = false;  // Items that were on the belts went to the player
		bool bOverflow = false;       // Some didn't fit and went into a crate
		FText Refused;                // Set when nothing was changed, and why
		TArray<TWeakObjectPtr<AFGBuildable>> Built; // The new belts and lifts, in the old run's order
		int32 SeedIndex = INDEX_NONE; // Which of them replaced the one the reverse started from
		FString Describe() const;
	};

	/**
	 * Seed, and with bWholeRun every belt and lift joined to it either way, through splitters and mergers along a
	 * manifold's line only (not off their sides). OutEnds counts where it meets something else. False when the run is longer than MaxReverseRun.
	 */
	bool TraceConveyorRun(AFGBuildable* Seed, bool bWholeRun, TArray<AFGBuildable*>& Out, int32& OutEnds);

	/**
	 * Rebuilds the run with its flow turned round. Belts and lifts keep their tier, recipe and paint, at no cost and no
	 * refund; splitters and mergers are turned half a turn in place. Items on the run go to Player.
	 * Nothing is changed when any of it can't be. Authority only.
	 */
	FReverseResult ReverseConveyors(UWorld* World, AFGCharacterPlayer* Player, AFGBuildable* Seed, bool bWholeRun);

	/**
	 * Sets one manufacturer to Recipe: its input and output items go to Player first (a crate drops for any that don't
	 * fit), as the machine's own screen does. Refused when the machine can't run Recipe. Authority only.
	 */
	bool SetMachineRecipe(AFGCharacterPlayer* Player, AFGBuildable* Building, UClass* Recipe);

	struct FRecipeResult
	{
		int32 Changed = 0;
		int32 Already = 0;   // Already ran it, so left alone with its items where they are
		int32 Failed = 0;
		FText MachineName;   // Of the first machine, for the message
		FString Describe(UClass* Recipe) const;
	};

	/** SetMachineRecipe on each machine that isn't already running Recipe. Authority only. */
	FRecipeResult SetRecipes(AFGCharacterPlayer* Player, const TArray<AFGBuildable*>& Machines, UClass* Recipe);

	/** Sets a machine's clock, clamped to what its shards allow. False when it has no clock speed. Authority only. */
	bool SetMachineClock(AFGBuildable* Building, float Potential);

	/** Pauses or resumes a machine. False when it isn't one. Authority only. */
	bool SetMachinePaused(AFGBuildable* Building, bool bPaused);

	/** Whether the inventory and the Dimensional Depot together hold Cost. */
	bool CanPay(UWorld* World, const UFGInventoryComponent* Inventory, const TArray<FItemAmount>& Cost);

	/** Takes Cost from the inventory first, then the depot. False when not all of it was there. */
	bool Pay(UWorld* World, UFGInventoryComponent* Inventory, const TArray<FItemAmount>& Cost);
}
