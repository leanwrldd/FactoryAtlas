// The game's map puts the build gun away: opening it drops whatever building, blueprint, dismantle or paint mode the
// gun held, with or without Atlas. Atlas keeps an eye on what the gun is doing while the map is closed, holds on to
// it when the map opens, and gives it back a few frames after the map closes, once the game is done with it.
// Only the local player's own gun is touched, through the same calls the build menu uses.

#include "AtlasSubsystem.h"
#include "Equipment/FGBuildGun.h"
#include "Equipment/FGBuildGunBuild.h"
#include "Equipment/FGBuildGunPaint.h"
#include "FactoryAtlas.h"
#include "FGCharacterPlayer.h"
#include "FGCustomizationRecipe.h"
#include "FGFactoryBlueprintTypes.h"
#include "FGRecipe.h"

namespace AtlasBuildGunDetail
{
	constexpr uint64 IdleForgetFrames = 10; // Away or idle this long with no map open: the player put it away
	constexpr uint64 FreshFrames = 15;      // What was seen this recently is what the map took
	constexpr int32 RestoreDelayFrames = 5; // After the map closes, before giving it back

	UAtlasSubsystem::FBuildGunMemory Read(AFGBuildGun* Gun)
	{
		UAtlasSubsystem::FBuildGunMemory Now;
		if (!Gun || !Gun->IsEquipped())
		{
			return Now;
		}
		Now.Frame = GFrameCounter;
		if (Gun->IsInState(EBuildGunState::BGS_BUILD))
		{
			UFGBuildGunStateBuild* Build = Cast<UFGBuildGunStateBuild>(Gun->GetBuildGunStateFor(EBuildGunState::BGS_BUILD));
			UClass* Recipe = Build ? Build->GetActiveRecipe().Get() : nullptr;
			if (Recipe)
			{
				Now.State = uint8(EBuildGunState::BGS_BUILD);
				Now.Recipe = Recipe;
				Now.Blueprint = Build->GetActiveBlueprintDescriptor();
			}
		}
		else if (Gun->IsInState(EBuildGunState::BGS_DISMANTLE))
		{
			Now.State = uint8(EBuildGunState::BGS_DISMANTLE);
		}
		else if (Gun->IsInState(EBuildGunState::BGS_PAINT))
		{
			UFGBuildGunStatePaint* Paint = Cast<UFGBuildGunStatePaint>(Gun->GetBuildGunStateFor(EBuildGunState::BGS_PAINT));
			Now.State = uint8(EBuildGunState::BGS_PAINT);
			Now.Recipe = Paint ? Paint->GetActiveRecipe().Get() : nullptr;
		}
		return Now;
	}

	const TCHAR* StateName(uint8 State)
	{
		switch (EBuildGunState(State))
		{
		case EBuildGunState::BGS_BUILD: return TEXT("build");
		case EBuildGunState::BGS_DISMANTLE: return TEXT("dismantle");
		case EBuildGunState::BGS_PAINT: return TEXT("paint");
		default: return TEXT("none");
		}
	}
}
using namespace AtlasBuildGunDetail;

void UAtlasSubsystem::StartBuildGunMemory()
{
	if (!BuildGunTicker.IsValid())
	{
		BuildGunTicker = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateWeakLambda(this, [this](float) { return TickBuildGunMemory(); }));
	}
}

void UAtlasSubsystem::StopBuildGunMemory()
{
	if (BuildGunTicker.IsValid())
	{
		FTSTicker::GetCoreTicker().RemoveTicker(BuildGunTicker);
		BuildGunTicker.Reset();
	}
	BuildGunSeen = FBuildGunMemory();
	BuildGunHeld = FBuildGunMemory();
	BuildGunRestoreWait = 0;
}

bool UAtlasSubsystem::TickBuildGunMemory()
{
	if (BuildGunRestoreWait > 0)
	{
		if (--BuildGunRestoreWait == 0)
		{
			RestoreBuildGun();
		}
		return true;
	}
	if (bGameMapShown)
	{
		return true;
	}
	AFGCharacterPlayer* Player = BeltPlayer();
	const FBuildGunMemory Now = Read(Player ? Player->GetBuildGun() : nullptr);
	if (Now.State != uint8(EBuildGunState::BGS_NONE))
	{
		BuildGunSeen = Now;
		BuildGunIdleFrames = 0;
	}
	else if (++BuildGunIdleFrames > IdleForgetFrames)
	{
		BuildGunSeen = FBuildGunMemory();
	}
	return true;
}

void UAtlasSubsystem::OnGameMapShown()
{
	if (bGameMapShown)
	{
		return; // Already open: what was kept stays kept
	}
	bGameMapShown = true;
	BuildGunRestoreWait = 0;
	// The game may already have put the gun away by now, so what was seen just before counts.
	const bool bFresh = BuildGunSeen.State != uint8(EBuildGunState::BGS_NONE) && GFrameCounter - BuildGunSeen.Frame <= FreshFrames;
	BuildGunHeld = bFresh ? BuildGunSeen : FBuildGunMemory();
	if (bFresh)
	{
		UE_LOG(LogFactoryAtlas, Display, TEXT("Build gun: map opened while in %s mode (%s%s), kept to give back"), StateName(BuildGunHeld.State),
			*GetNameSafe(BuildGunHeld.Recipe.Get()), BuildGunHeld.Blueprint.IsValid() ? TEXT(", blueprint") : TEXT(""));
	}
}

void UAtlasSubsystem::OnGameMapHidden()
{
	bGameMapShown = false;
	BuildGunSeen = FBuildGunMemory();
	BuildGunIdleFrames = 0;
	if (BuildGunHeld.State != uint8(EBuildGunState::BGS_NONE))
	{
		BuildGunRestoreWait = RestoreDelayFrames;
	}
}

void UAtlasSubsystem::RestoreBuildGun()
{
	const FBuildGunMemory Held = BuildGunHeld;
	BuildGunHeld = FBuildGunMemory();
	AFGCharacterPlayer* Player = BeltPlayer();
	AFGBuildGun* Gun = Player ? Player->GetBuildGun() : nullptr;
	if (bGameMapShown || !Gun || Held.State == uint8(EBuildGunState::BGS_NONE))
	{
		return;
	}
	// The game, or the player, already has the gun doing something: that wins.
	if (Read(Gun).State != uint8(EBuildGunState::BGS_NONE))
	{
		UE_LOG(LogFactoryAtlas, Verbose, TEXT("Build gun: already busy after the map, nothing given back"));
		return;
	}
	// Not in hand: take it out the way the hotbar does, which puts it in the arms properly and hands back the
	// held item afterwards. Equipping it directly leaves the game's arm slot out of step with the gun, which
	// shows as an invisible gun and later trips the game's own "build gun not in hand" check.
	if (!Gun->IsEquipped() || Player->GetEquipmentInSlot(EEquipmentSlot::ES_ARMS) != Gun)
	{
		switch (EBuildGunState(Held.State))
		{
		case EBuildGunState::BGS_BUILD:
			if (UFGBlueprintDescriptor* Blueprint = Held.Blueprint.Get())
			{
				Player->HotKeyBlueprint(Blueprint->GetBlueprintNameAsString());
			}
			else if (Held.Recipe.Get())
			{
				Player->HotKeyRecipe(TSubclassOf<UFGRecipe>(Held.Recipe.Get()));
			}
			break;
		case EBuildGunState::BGS_DISMANTLE:
			if (Player->CanEquipBuildGunForDismantle())
			{
				Player->HotKeyDismantle();
			}
			break;
		case EBuildGunState::BGS_PAINT:
			if (Player->CanEquipBuildGunForPaint())
			{
				Player->HotKeyPaint(TSubclassOf<UFGCustomizationRecipe>(Held.Recipe.Get()));
			}
			break;
		default:
			break;
		}
		UE_LOG(LogFactoryAtlas, Display, TEXT("Build gun: taken out again in %s mode (%s)"), StateName(Held.State), *GetNameSafe(Held.Recipe.Get()));
		return;
	}

	switch (EBuildGunState(Held.State))
	{
	case EBuildGunState::BGS_BUILD:
	{
		UClass* Recipe = Held.Recipe.Get();
		if (!Recipe)
		{
			return;
		}
		if (UFGBlueprintDescriptor* Blueprint = Held.Blueprint.Get())
		{
			if (UFGBuildGunStateBuild* Build = Cast<UFGBuildGunStateBuild>(Gun->GetBuildGunStateFor(EBuildGunState::BGS_BUILD)))
			{
				Build->SetActiveBlueprintDescriptor(Blueprint);
			}
		}
		Gun->GotoBuildState(TSubclassOf<UFGRecipe>(Recipe));
		break;
	}
	case EBuildGunState::BGS_DISMANTLE:
		Gun->GotoDismantleState();
		break;
	case EBuildGunState::BGS_PAINT:
		Gun->GotoPaintState(TSubclassOf<UFGCustomizationRecipe>(Held.Recipe.Get()));
		break;
	default:
		return;
	}
	UE_LOG(LogFactoryAtlas, Display, TEXT("Build gun: given back in %s mode (%s%s)"), StateName(Held.State), *GetNameSafe(Held.Recipe.Get()),
		Held.Blueprint.IsValid() ? TEXT(", blueprint") : TEXT(""));
}
