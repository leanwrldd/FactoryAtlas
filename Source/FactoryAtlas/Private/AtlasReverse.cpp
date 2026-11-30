// Reversing a belt from the map. The game has no reverse of its own, so everything on the run is rebuilt where it
// stands with its flow turned round: a belt gets its spline backwards, a lift gets its two ends swapped, and a splitter
// or merger is swapped for the building that is its mirror (a splitter for a merger and back), turned so its ports land
// where the old ones were. Belts and lifts keep their class, so the same tier and recipe, and cost nothing and give
// nothing back; a swapped splitter or merger costs the difference between the two recipes. Paint carries over. Items
// that were on the run go to the player's inventory, as dismantling does.
//
// Everything joined inside the run stays joined. Where the run meets a machine it can't stay on it: a machine's output
// can't feed the run's output. So each end is joined to whatever free port of the right way round sits in the same
// place, and is left loose when there is none, which the result says.
//
// The work is in AtlasHost, which a dedicated server has, so a client asks the host through AtlasRemoteCall.

#include "AtlasRemoteCall.h"
#include "AtlasSubsystem.h"

#include "Buildables/FGBuildable.h"
#include "Buildables/FGBuildableAttachmentMerger.h"
#include "Buildables/FGBuildableAttachmentSplitter.h"
#include "Buildables/FGBuildableConveyorAttachment.h"
#include "Buildables/FGBuildableConveyorBase.h"
#include "Buildables/FGBuildableConveyorBelt.h"
#include "Buildables/FGBuildableConveyorLift.h"
#include "Buildables/FGBuildableMergerPriority.h"
#include "Buildables/FGBuildablePassthrough.h"
#include "Buildables/FGBuildableSplitterSmart.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "Engine/SCS_Node.h"
#include "Engine/SimpleConstructionScript.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "Equipment/FGBuildGun.h"
#include "FactoryAtlas.h"
#include "FGBlueprintProxy.h"
#include "FGBuildableSubsystem.h"
#include "FGCharacterPlayer.h"
#include "FGDismantleInterface.h"
#include "FGFactoryConnectionComponent.h"
#include "FGGameState.h"
#include "FGInventoryComponent.h"
#include "FGRecipe.h"
#include "FGRecipeManager.h"
#include "ItemAmount.h"
#include "Resources/FGBuildingDescriptor.h"
#include "Resources/FGItemDescriptor.h"
#include "UObject/UObjectHash.h"
#include "UObject/UnrealType.h"

using namespace Atlas;

/** A friend of AFGBuildable (Config/AccessTransformers.ini), for what a building holds without its refund. */
class FAtlasReverseAccess
{
public:
	static void HeldItems(const AFGBuildable* Building, TArray<FInventoryStack>& Out)
	{
		Building->GetDismantleInventoryReturns(Out);
	}
};

namespace AtlasReverseDetail
{
	/** How far a rebuilt port may land from where the old one was. */
	constexpr double PortToleranceCm = 10.0;

	bool IsOnRun(const AActor* Actor)
	{
		const AFGBuildable* Building = Cast<AFGBuildable>(Actor);
		return IsValid(Building) && !Building->IsActorBeingDestroyed()
			&& (Building->IsA<AFGBuildableConveyorBase>() || Building->IsA<AFGBuildableConveyorAttachment>());
	}

	void Ports(const AActor* Actor, TArray<UFGFactoryConnectionComponent*>& Out)
	{
		Out.Reset();
		if (const AFGBuildableConveyorBase* Conveyor = Cast<AFGBuildableConveyorBase>(Actor))
		{
			// Input then output, so a conveyor's ports are always in the same order.
			Out.Add(Conveyor->GetConnection0());
			Out.Add(Conveyor->GetConnection1());
			return;
		}
		TInlineComponentArray<UFGFactoryConnectionComponent*> Components(Actor);
		for (UFGFactoryConnectionComponent* Component : Components)
		{
			const EFactoryConnectionDirection Direction = Component ? Component->GetDirection() : EFactoryConnectionDirection::FCD_SNAP_ONLY;
			if (Direction == EFactoryConnectionDirection::FCD_INPUT || Direction == EFactoryConnectionDirection::FCD_OUTPUT)
			{
				Out.Add(Component);
			}
		}
	}

	UFGFactoryConnectionComponent* Partner(const UFGFactoryConnectionComponent* Port)
	{
		return Port && Port->IsConnected() ? Port->GetConnection() : nullptr;
	}

	bool Opposite(EFactoryConnectionDirection A, EFactoryConnectionDirection B)
	{
		return (A == EFactoryConnectionDirection::FCD_INPUT && B == EFactoryConnectionDirection::FCD_OUTPUT)
			|| (A == EFactoryConnectionDirection::FCD_OUTPUT && B == EFactoryConnectionDirection::FCD_INPUT);
	}

	/** A port as a building lays it out: where it sits on the building, which way it faces, which way items go. */
	struct FReversePortShape
	{
		FTransform Relative;
		EFactoryConnectionDirection Direction = EFactoryConnectionDirection::FCD_INPUT;
	};

	void LiveShape(const AActor* Actor, TArray<FReversePortShape>& Out)
	{
		Out.Reset();
		TArray<UFGFactoryConnectionComponent*> Found;
		Ports(Actor, Found);
		for (const UFGFactoryConnectionComponent* Port : Found)
		{
			Out.Add({ Port->GetComponentTransform().GetRelativeTransform(Actor->GetActorTransform()), Port->GetDirection() });
		}
	}

	/**
	 * The ports a class builds with. One standing in the world is the surest; otherwise the class's own templates, the
	 * blueprint's components first, as the game's splitters and mergers make their ports there.
	 */
	bool ClassShape(UWorld* World, UClass* Class, TArray<FReversePortShape>& Out)
	{
		Out.Reset();
		for (TActorIterator<AFGBuildableConveyorAttachment> It(World, Class); It; ++It)
		{
			if (It->GetClass() == Class && !It->IsActorBeingDestroyed())
			{
				LiveShape(*It, Out);
				if (!Out.IsEmpty())
				{
					return true;
				}
			}
		}
		for (UClass* At = Class; At; At = At->GetSuperClass())
		{
			const UBlueprintGeneratedClass* Blueprint = Cast<UBlueprintGeneratedClass>(At);
			const USimpleConstructionScript* Script = Blueprint ? Blueprint->SimpleConstructionScript.Get() : nullptr;
			if (!Script)
			{
				continue;
			}
			const TArray<USCS_Node*> Nodes = Script->GetAllNodes();
			TMap<const USCS_Node*, const USCS_Node*> Parents;
			for (const USCS_Node* Node : Nodes)
			{
				if (!Node)
				{
					continue;
				}
				for (const USCS_Node* Child : Node->GetChildNodes())
				{
					Parents.Add(Child, Node);
				}
			}
			const TArray<USCS_Node*>& Roots = Script->GetRootNodes();
			for (const USCS_Node* Node : Nodes)
			{
				const UFGFactoryConnectionComponent* Template = Node ? Cast<UFGFactoryConnectionComponent>(Node->ComponentTemplate) : nullptr;
				const EFactoryConnectionDirection Direction = Template ? Template->GetDirection() : EFactoryConnectionDirection::FCD_SNAP_ONLY;
				if (Direction != EFactoryConnectionDirection::FCD_INPUT && Direction != EFactoryConnectionDirection::FCD_OUTPUT)
				{
					continue;
				}
				// Up through the components it hangs off; the root's own place becomes the actor's, so it stops there.
				FTransform Relative = Template->GetRelativeTransform();
				for (const USCS_Node* const* Parent = Parents.Find(Node); Parent && !Roots.Contains(const_cast<USCS_Node*>(*Parent)); Parent = Parents.Find(*Parent))
				{
					if (const USceneComponent* Scene = Cast<USceneComponent>((*Parent)->ComponentTemplate))
					{
						Relative = Relative * Scene->GetRelativeTransform();
					}
				}
				Out.Add({ Relative, Direction });
			}
		}
		if (Out.IsEmpty())
		{
			ForEachObjectWithOuter(Class->GetDefaultObject(), [&Out](UObject* Object)
			{
				const UFGFactoryConnectionComponent* Native = Cast<UFGFactoryConnectionComponent>(Object);
				if (Native && (Native->GetDirection() == EFactoryConnectionDirection::FCD_INPUT || Native->GetDirection() == EFactoryConnectionDirection::FCD_OUTPUT))
				{
					Out.Add({ Native->GetRelativeTransform(), Native->GetDirection() });
				}
			}, false);
		}
		return !Out.IsEmpty();
	}

	/**
	 * Turns a building with the New layout on the Old one's spot until every old port has a new one in its place, facing
	 * the same way with items going the other way. Half a turn first, as a merger is a splitter turned round.
	 */
	bool FitMirror(const TArray<FReversePortShape>& Old, const FTransform& OldPlace, const TArray<FReversePortShape>& New, FTransform& OutPlace)
	{
		if (Old.Num() != New.Num() || Old.IsEmpty())
		{
			return false;
		}
		for (const double Yaw : { 180.0, 0.0, 90.0, 270.0 })
		{
			const FTransform Place(OldPlace.GetRotation() * FQuat(FVector::UpVector, FMath::DegreesToRadians(Yaw)), OldPlace.GetLocation());
			TArray<bool> Used;
			Used.Init(false, New.Num());
			bool bAll = true;
			for (const FReversePortShape& Was : Old)
			{
				const FTransform WasWorld = Was.Relative * OldPlace;
				int32 Match = INDEX_NONE;
				for (int32 Index = 0; Index < New.Num() && Match == INDEX_NONE; Index++)
				{
					const FTransform Now = New[Index].Relative * Place;
					if (!Used[Index] && Opposite(Was.Direction, New[Index].Direction)
						&& FVector::Dist(Now.GetLocation(), WasWorld.GetLocation()) <= PortToleranceCm
						&& FVector::DotProduct(Now.GetRotation().GetForwardVector(), WasWorld.GetRotation().GetForwardVector()) > 0.9)
					{
						Match = Index;
					}
				}
				if (Match == INDEX_NONE)
				{
					bAll = false;
					break;
				}
				Used[Match] = true;
			}
			if (bAll)
			{
				OutPlace = Place;
				return true;
			}
		}
		return false;
	}

	/** An attachment that keeps settings a plain one doesn't: a smart or programmable splitter's rules, a priority merger's order. */
	bool HasSettings(const UClass* Class)
	{
		return Class->IsChildOf<AFGBuildableSplitterSmart>() || Class->IsChildOf<AFGBuildableMergerPriority>();
	}

	struct FReverseAttachmentChoice
	{
		UClass* Class = nullptr;
		TSubclassOf<UFGRecipe> Recipe;
		TArray<FReversePortShape> Shape;
	};

	/** The unlocked splitters, mergers and other conveyor attachments, plain ones first. */
	TArray<FReverseAttachmentChoice> UnlockedAttachments(UWorld* World)
	{
		TArray<FReverseAttachmentChoice> Out;
		AFGRecipeManager* Recipes = World ? AFGRecipeManager::Get(World) : nullptr;
		if (!Recipes)
		{
			return Out;
		}
		for (const TSubclassOf<UFGRecipe>& Recipe : Recipes->GetAllAvailableRecipes())
		{
			const TArray<FItemAmount> Products = UFGRecipe::GetProducts(Recipe);
			if (Products.IsEmpty() || !Products[0].ItemClass || !Products[0].ItemClass->IsChildOf(UFGBuildingDescriptor::StaticClass()))
			{
				continue;
			}
			UClass* Buildable = UFGBuildingDescriptor::GetBuildableClass(TSubclassOf<UFGBuildingDescriptor>(Products[0].ItemClass));
			if (!Buildable || !Buildable->IsChildOf<AFGBuildableConveyorAttachment>()
				|| Out.ContainsByPredicate([Buildable](const FReverseAttachmentChoice& Other) { return Other.Class == Buildable; }))
			{
				continue;
			}
			FReverseAttachmentChoice Choice;
			Choice.Class = Buildable;
			Choice.Recipe = Recipe;
			if (ClassShape(World, Buildable, Choice.Shape))
			{
				Out.Add(MoveTemp(Choice));
			}
		}
		Out.StableSort([](const FReverseAttachmentChoice& A, const FReverseAttachmentChoice& B) { return !HasSettings(A.Class) && HasSettings(B.Class); });
		return Out;
	}

	FString ItemName(UClass* Item)
	{
		return UFGItemDescriptor::GetItemName(TSubclassOf<UFGItemDescriptor>(Item)).ToString();
	}

	FString BuildingName(const AActor* Actor)
	{
		const AFGBuildable* Building = Cast<AFGBuildable>(Actor);
		return Building && !Building->mDisplayName.IsEmpty() ? Building->mDisplayName.ToString() : FString(TEXT("building"));
	}

	enum class EReverseKind : uint8 { Belt, Lift, Attachment };

	/** One thing on the run to rebuild, and how. */
	struct FReversePlan
	{
		AFGBuildable* Old = nullptr;
		EReverseKind Kind = EReverseKind::Belt;
		UClass* Class = nullptr;
		FTransform Transform;
		TArray<FSplinePointData> Spline;
		FTransform TopRelative;
		TSubclassOf<UFGRecipe> Recipe;
		FFactoryCustomizationData Paint;
		AFGBlueprintProxy* Group = nullptr;
		bool bLosesSettings = false;
		// The old ports, and where each one was and which way items went through it.
		TArray<UFGFactoryConnectionComponent*> OldPorts;
		TArray<FVector> PortAt;
		TArray<EFactoryConnectionDirection> PortDirection;
		// The new port in each old one's place. A conveyor's are known once spawned, an attachment's once finished.
		TArray<UFGFactoryConnectionComponent*> NewPorts;
		AFGBuildable* New = nullptr;
		bool bFinished = false;
	};

	struct FReverseEdge
	{
		int32 A = INDEX_NONE;
		int32 PortA = INDEX_NONE;
		int32 B = INDEX_NONE;
		int32 PortB = INDEX_NONE;
	};

	/** Where the run met something outside it. */
	struct FReverseEnd
	{
		int32 Plan = INDEX_NONE;
		int32 Port = INDEX_NONE;
		UFGFactoryConnectionComponent* Was = nullptr;
	};

	/** A floor or wall hole that holds one of the old ports, to be pointed at the new one in the same place. */
	struct FReverseHoleSlot
	{
		AFGBuildablePassthrough* Hole = nullptr;
		bool bTop = false;
		int32 Plan = INDEX_NONE;
		int32 Port = INDEX_NONE;
	};

	FStructProperty* LiftTopProperty()
	{
		FStructProperty* Top = FindFProperty<FStructProperty>(AFGBuildableConveyorLift::StaticClass(), TEXT("mTopTransform"));
		return Top && Top->Struct == TBaseStructure<FTransform>::Get() ? Top : nullptr;
	}

	/** Copies a property the lift keeps to itself (its holes, its rotation flag) from the old lift onto the new one. */
	void CopyLiftProperty(const AFGBuildableConveyorLift* From, AFGBuildableConveyorLift* To, const TCHAR* Name)
	{
		if (FProperty* Property = FindFProperty<FProperty>(AFGBuildableConveyorLift::StaticClass(), Name))
		{
			Property->CopyCompleteValue(Property->ContainerPtrToValuePtr<void>(To), Property->ContainerPtrToValuePtr<void>(From));
		}
	}

	/** The belt's spline in world space, backwards, with the new actor at its new start. */
	bool PlanBelt(AFGBuildableConveyorBelt* Belt, FReversePlan& Plan)
	{
		const TArray<FSplinePointData>& Points = Belt->GetSplinePointData();
		if (Points.Num() < 2)
		{
			return false;
		}
		const FTransform Old = Belt->GetActorTransform();
		TArray<FSplinePointData> World;
		for (int32 Index = Points.Num() - 1; Index >= 0; Index--)
		{
			// Backwards, a point is reached by what used to leave it and left by what used to reach it.
			FSplinePointData Point = Points[Index];
			Point.Location = Old.TransformPosition(Points[Index].Location);
			Point.ArriveTangent = -Old.TransformVector(Points[Index].LeaveTangent);
			Point.LeaveTangent = -Old.TransformVector(Points[Index].ArriveTangent);
			World.Add(Point);
		}
		Plan.Transform = FTransform(Old.GetRotation(), World[0].Location);
		for (FSplinePointData& Point : World)
		{
			Point.Location = Plan.Transform.InverseTransformPosition(Point.Location);
			Point.ArriveTangent = Plan.Transform.InverseTransformVector(Point.ArriveTangent);
			Point.LeaveTangent = Plan.Transform.InverseTransformVector(Point.LeaveTangent);
		}
		Plan.Spline = MoveTemp(World);
		return true;
	}

	/**
	 * The lift with its ends swapped. The input is always at the lift's own place and the output at its top, so the new
	 * lift stands where the old output was and reaches to where the old input was. Where each port sits on its end is
	 * read off the old lift rather than assumed, so the new ports land on the old ones' places, facing the same way.
	 */
	bool PlanLift(AFGBuildableConveyorLift* Lift, FReversePlan& Plan, FString& OutWhy)
	{
		UFGFactoryConnectionComponent* Input = Lift->GetConnection0();
		UFGFactoryConnectionComponent* Output = Lift->GetConnection1();
		if (!Input || !Output || !LiftTopProperty())
		{
			OutWhy = TEXT("a lift Atlas doesn't know how to turn round");
			return false;
		}
		const FTransform Actor = Lift->GetActorTransform();
		const FTransform TopWorld = Lift->GetTopTransform() * Actor;
		const FTransform InputWorld = Input->GetComponentTransform();
		const FTransform OutputWorld = Output->GetComponentTransform();
		const FTransform InputOnEnd = InputWorld.GetRelativeTransform(Actor);
		const FTransform OutputOnEnd = OutputWorld.GetRelativeTransform(TopWorld);
		FTransform NewActor = InputOnEnd.Inverse() * OutputWorld;
		FTransform NewTop = OutputOnEnd.Inverse() * InputWorld;
		NewActor.SetScale3D(FVector::OneVector);
		NewTop.SetScale3D(FVector::OneVector);
		const FTransform TopRelative = NewTop.GetRelativeTransform(NewActor);
		// A lift only goes straight up or down from its own place; anything else means the read-off was wrong.
		if (FVector2D(TopRelative.GetTranslation()).Size() > 1.0 || FMath::Abs(TopRelative.GetTranslation().Z) < 1.0
			|| !NewActor.GetRotation().GetUpVector().Equals(FVector::UpVector, 0.01))
		{
			UE_LOG(LogFactoryAtlas, Warning, TEXT("Reverse: won't turn %s round, the new top would be at %s from its base"),
				*Lift->GetName(), *TopRelative.GetTranslation().ToCompactString());
			OutWhy = TEXT("a lift Atlas couldn't work out the shape of");
			return false;
		}
		Plan.Transform = NewActor;
		Plan.TopRelative = TopRelative;
		return true;
	}

	/** The new attachment's port in each old one's place, items going the other way. */
	void FindAttachmentPorts(FReversePlan& Plan)
	{
		TArray<UFGFactoryConnectionComponent*> Found;
		Ports(Plan.New, Found);
		Plan.NewPorts.Init(nullptr, Plan.OldPorts.Num());
		for (int32 Index = 0; Index < Plan.OldPorts.Num(); Index++)
		{
			for (UFGFactoryConnectionComponent* Port : Found)
			{
				if (Opposite(Plan.PortDirection[Index], Port->GetDirection()) && !Plan.NewPorts.Contains(Port)
					&& FVector::Dist(Port->GetComponentLocation(), Plan.PortAt[Index]) <= PortToleranceCm)
				{
					Plan.NewPorts[Index] = Port;
					break;
				}
			}
		}
	}

	/** Whether every new port came out where the old one was. */
	bool LinedUp(const FReversePlan& Plan)
	{
		for (int32 Index = 0; Index < Plan.PortAt.Num(); Index++)
		{
			const UFGFactoryConnectionComponent* Port = Plan.NewPorts.IsValidIndex(Index) ? Plan.NewPorts[Index] : nullptr;
			if (!Port || FVector::Dist(Port->GetComponentLocation(), Plan.PortAt[Index]) > PortToleranceCm)
			{
				return false;
			}
		}
		return true;
	}

	/** "2 Iron Rod and 1 more", largest first. */
	FString ListItems(TArray<TPair<UClass*, int32>> Items)
	{
		Items.Sort([](const TPair<UClass*, int32>& A, const TPair<UClass*, int32>& B) { return A.Value > B.Value; });
		TArray<FString> Parts;
		for (int32 Index = 0; Index < Items.Num() && Index < 3; Index++)
		{
			Parts.Add(FString::Printf(TEXT("%d %s"), Items[Index].Value, *ItemName(Items[Index].Key)));
		}
		FString Text = FString::Join(Parts, TEXT(", "));
		if (Items.Num() > 3)
		{
			Text += FString::Printf(TEXT(" and %d more"), Items.Num() - 3);
		}
		return Text;
	}
}

bool AtlasHost::TraceConveyorRun(AFGBuildable* Seed, bool bWholeRun, TArray<AFGBuildable*>& Out, int32& OutEnds)
{
	Out.Reset();
	OutEnds = 0;
	if (!AtlasReverseDetail::IsOnRun(Seed))
	{
		return false;
	}
	// Breadth first through belts, lifts, splitters and mergers, both ways; anything else is where the run ends.
	TSet<AFGBuildable*> Seen = { Seed };
	Out.Add(Seed);
	TArray<UFGFactoryConnectionComponent*> Found;
	for (int32 Head = 0; Head < Out.Num(); Head++)
	{
		AtlasReverseDetail::Ports(Out[Head], Found);
		for (UFGFactoryConnectionComponent* Port : Found)
		{
			UFGFactoryConnectionComponent* Other = AtlasReverseDetail::Partner(Port);
			if (!Other)
			{
				continue;
			}
			AFGBuildable* Next = Cast<AFGBuildable>(Other->GetOwner());
			if (!bWholeRun || !AtlasReverseDetail::IsOnRun(Next))
			{
				OutEnds++;
				continue;
			}
			if (Seen.Contains(Next))
			{
				continue;
			}
			if (Out.Num() >= MaxReverseRun)
			{
				return false;
			}
			Seen.Add(Next);
			Out.Add(Next);
		}
	}
	return true;
}

FString AtlasHost::FReverseResult::Describe() const
{
	if (!Refused.IsEmpty())
	{
		return FString::Printf(TEXT("Not reversed: %s."), *Refused.ToString());
	}
	TArray<FString> Parts;
	const auto Count = [&Parts](int32 Number, const TCHAR* One, const TCHAR* Many)
	{
		if (Number > 0)
		{
			Parts.Add(FString::Printf(TEXT("%d %s"), Number, Number == 1 ? One : Many));
		}
	};
	Count(Belts, TEXT("belt"), TEXT("belts"));
	Count(Lifts, TEXT("lift"), TEXT("lifts"));
	Count(Swapped, TEXT("splitter or merger turned round"), TEXT("splitters and mergers turned round"));
	FString Text = TEXT("Reversed ") + FString::Join(Parts, TEXT(", ")) + TEXT(".");
	if (!CostText.IsEmpty())
	{
		Text += TEXT(" ") + CostText + TEXT(".");
	}
	if (SettingsLost > 0)
	{
		Text += FString::Printf(TEXT(" %d had splitter rules or merger priorities, which the new ones start without."), SettingsLost);
	}
	if (!LooseFrom.IsEmpty())
	{
		Text += FString::Printf(TEXT(" Now loose where it met the %s, which can't take it the other way."), *FString::Join(LooseFrom, TEXT(" and the ")));
	}
	if (Misplaced > 0)
	{
		Text += FString::Printf(TEXT(" %d didn't line up with the old one and may need a look."), Misplaced);
	}
	if (bItemsReturned)
	{
		Text += bOverflow ? TEXT(" Items on it came to you; what didn't fit is in a crate next to you.") : TEXT(" Items on it came to you.");
	}
	return Text;
}

AtlasHost::FReverseResult AtlasHost::ReverseConveyors(UWorld* World, AFGCharacterPlayer* Player, AFGBuildable* Seed, bool bWholeRun)
{
	FReverseResult Result;
	const auto Refuse = [&Result](const FString& Why)
	{
		Result.Refused = FText::FromString(Why);
		return Result;
	};
	AFGBuildableSubsystem* Buildables = World ? AFGBuildableSubsystem::Get(World) : nullptr;
	UFGInventoryComponent* Inventory = Player && Player->GetBuildGun() ? Player->GetBuildGun()->GetInventory() : nullptr;
	if (!Buildables || !Inventory || !AtlasReverseDetail::IsOnRun(Seed) || !Seed->HasAuthority())
	{
		return Refuse(TEXT("that belt can't be changed right now"));
	}

	// The host traces the run itself rather than taking a client's list.
	TArray<AFGBuildable*> Run;
	int32 EndCount = 0;
	if (!TraceConveyorRun(Seed, bWholeRun, Run, EndCount))
	{
		return Refuse(FString::Printf(TEXT("the run is longer than %d belts, lifts, splitters and mergers"), MaxReverseRun));
	}

	// Everything is checked and worked out before anything is touched, so a refusal leaves the run as it was.
	TArray<AtlasReverseDetail::FReverseAttachmentChoice> Attachments;
	bool bAttachmentsListed = false;
	TArray<AtlasReverseDetail::FReversePlan> Plans;
	Plans.Reserve(Run.Num());
	TMap<UClass*, int32> Net;
	for (AFGBuildable* Building : Run)
	{
		if (Building->GetBlueprintDesigner())
		{
			return Refuse(TEXT("belts in a blueprint designer are left for the build gun"));
		}
		const AFGBuildableConveyorBase* Conveyor = Cast<AFGBuildableConveyorBase>(Building);
		if (Conveyor && Conveyor->HasAnyThroughputMonitorsAttached())
		{
			return Refuse(TEXT("belts with a throughput monitor are left for the build gun"));
		}
		if (!Building->Implements<UFGDismantleInterface>() || !IFGDismantleInterface::Execute_CanDismantle(Building))
		{
			return Refuse(FString::Printf(TEXT("the game won't let the %s go"), *AtlasReverseDetail::BuildingName(Building)));
		}
		AtlasReverseDetail::FReversePlan& Plan = Plans.AddDefaulted_GetRef();
		Plan.Old = Building;
		Plan.Class = Building->GetClass();
		Plan.Recipe = Building->GetBuiltWithRecipe();
		Plan.Paint = Building->GetCustomizationData_Native();
		Plan.Group = Building->GetBlueprintProxy();
		AtlasReverseDetail::Ports(Building, Plan.OldPorts);
		for (const UFGFactoryConnectionComponent* Port : Plan.OldPorts)
		{
			if (!Port)
			{
				return Refuse(TEXT("one of the belts has no ends"));
			}
			Plan.PortAt.Add(Port->GetComponentLocation());
			Plan.PortDirection.Add(Port->GetDirection());
		}
		FString Why;
		if (AFGBuildableConveyorBelt* Belt = Cast<AFGBuildableConveyorBelt>(Building))
		{
			if (!AtlasReverseDetail::PlanBelt(Belt, Plan))
			{
				return Refuse(TEXT("one of the belts has no shape to turn round"));
			}
		}
		else if (AFGBuildableConveyorLift* Lift = Cast<AFGBuildableConveyorLift>(Building))
		{
			Plan.Kind = AtlasReverseDetail::EReverseKind::Lift;
			if (!AtlasReverseDetail::PlanLift(Lift, Plan, Why))
			{
				return Refuse(Why);
			}
		}
		else if (Building->IsA<AFGBuildableConveyorAttachment>())
		{
			// A splitter turned round is a merger: whichever unlocked building has its ports in the old one's places,
			// facing the same way, with items going the other way.
			Plan.Kind = AtlasReverseDetail::EReverseKind::Attachment;
			if (!bAttachmentsListed)
			{
				Attachments = AtlasReverseDetail::UnlockedAttachments(World);
				bAttachmentsListed = true;
			}
			TArray<AtlasReverseDetail::FReversePortShape> OldShape;
			AtlasReverseDetail::LiveShape(Building, OldShape);
			const AtlasReverseDetail::FReverseAttachmentChoice* Chosen = nullptr;
			for (const AtlasReverseDetail::FReverseAttachmentChoice& Choice : Attachments)
			{
				if (AtlasReverseDetail::FitMirror(OldShape, Building->GetActorTransform(), Choice.Shape, Plan.Transform))
				{
					Chosen = &Choice;
					break;
				}
			}
			if (!Chosen)
			{
				return Refuse(FString::Printf(TEXT("no unlocked building is the %s turned round"), *AtlasReverseDetail::BuildingName(Building)));
			}
			Plan.Class = Chosen->Class;
			Plan.bLosesSettings = AtlasReverseDetail::HasSettings(Building->GetClass());
			const TSubclassOf<UFGRecipe> OldRecipe = Plan.Recipe;
			Plan.Recipe = Chosen->Recipe;
			if (Plan.Class != Building->GetClass())
			{
				// The difference between the two recipes, as the build gun would charge building one and give back the other.
				for (const FItemAmount& Item : UFGRecipe::GetIngredients(World, Chosen->Recipe))
				{
					Net.FindOrAdd(Item.ItemClass.Get()) += Item.Amount;
				}
				if (OldRecipe)
				{
					for (const FItemAmount& Item : UFGRecipe::GetIngredients(World, OldRecipe))
					{
						Net.FindOrAdd(Item.ItemClass.Get()) -= Item.Amount;
					}
				}
			}
		}
		else
		{
			return Refuse(FString::Printf(TEXT("the %s isn't something Atlas knows how to turn round"), *AtlasReverseDetail::BuildingName(Building)));
		}
	}

	// What it costs: nothing for belts and lifts, the difference for splitters and mergers.
	TArray<FItemAmount> Cost;
	TArray<TPair<UClass*, int32>> Costs;
	TArray<TPair<UClass*, int32>> Returns;
	const bool bFree = Inventory->GetNoBuildCost();
	for (const TPair<UClass*, int32>& Pair : Net)
	{
		if (!Pair.Key || Pair.Value == 0 || bFree)
		{
			continue;
		}
		if (Pair.Value > 0)
		{
			Cost.Add(FItemAmount(TSubclassOf<UFGItemDescriptor>(Pair.Key), Pair.Value));
			Costs.Add(Pair);
		}
		else
		{
			Returns.Add(TPair<UClass*, int32>(Pair.Key, -Pair.Value));
		}
	}
	if (!Cost.IsEmpty() && !CanPay(World, Inventory, Cost))
	{
		return Refuse(FString::Printf(TEXT("turning the splitters and mergers round needs %s"), *AtlasReverseDetail::ListItems(Costs)));
	}

	// How everything on the run is joined, inside it and to what is outside it.
	TArray<AtlasReverseDetail::FReverseEdge> Edges;
	TArray<AtlasReverseDetail::FReverseEnd> Ends;
	TMap<UFGFactoryConnectionComponent*, TPair<int32, int32>> PortOf;
	for (int32 Index = 0; Index < Plans.Num(); Index++)
	{
		for (int32 Port = 0; Port < Plans[Index].OldPorts.Num(); Port++)
		{
			PortOf.Add(Plans[Index].OldPorts[Port], TPair<int32, int32>(Index, Port));
		}
	}
	for (int32 Index = 0; Index < Plans.Num(); Index++)
	{
		for (int32 Port = 0; Port < Plans[Index].OldPorts.Num(); Port++)
		{
			UFGFactoryConnectionComponent* Other = AtlasReverseDetail::Partner(Plans[Index].OldPorts[Port]);
			if (!Other)
			{
				continue;
			}
			if (const TPair<int32, int32>* Inside = PortOf.Find(Other))
			{
				if (Inside->Key > Index || (Inside->Key == Index && Inside->Value > Port))
				{
					Edges.Add({ Index, Port, Inside->Key, Inside->Value });
				}
				continue;
			}
			Ends.Add({ Index, Port, Other });
		}
	}

	// Floor and wall holes hold the ports that end in them; they are pointed at the new ones afterwards.
	TArray<AtlasReverseDetail::FReverseHoleSlot> Holes;
	for (TActorIterator<AFGBuildablePassthrough> It(World); It; ++It)
	{
		AFGBuildablePassthrough* Hole = *It;
		for (const bool bTop : { true, false })
		{
			UFGFactoryConnectionComponent* Held = bTop ? Hole->GetTopSnappedConnection<UFGFactoryConnectionComponent>()
				: Hole->GetBottomSnappedConnection<UFGFactoryConnectionComponent>();
			if (const TPair<int32, int32>* Found = Held ? PortOf.Find(Held) : nullptr)
			{
				Holes.Add({ Hole, bTop, Found->Key, Found->Value });
			}
		}
	}

	// Spawned but not finished, so a failure here still leaves the old run standing.
	for (AtlasReverseDetail::FReversePlan& Plan : Plans)
	{
		Plan.New = Buildables->BeginSpawnBuildable(Plan.Class, Plan.Transform);
		if (!Plan.New)
		{
			for (AtlasReverseDetail::FReversePlan& Undo : Plans)
			{
				if (Undo.New)
				{
					Undo.New->Destroy();
				}
			}
			return Refuse(TEXT("the game wouldn't make a new one"));
		}
		Plan.New->SetBuiltWithRecipe(Plan.Recipe);
		if (Plan.Kind == AtlasReverseDetail::EReverseKind::Lift)
		{
			AFGBuildableConveyorLift* OldLift = CastChecked<AFGBuildableConveyorLift>(Plan.Old);
			AFGBuildableConveyorLift* NewLift = CastChecked<AFGBuildableConveyorLift>(Plan.New);
			FStructProperty* Top = AtlasReverseDetail::LiftTopProperty();
			Top->CopyCompleteValue(Top->ContainerPtrToValuePtr<void>(NewLift), &Plan.TopRelative);
			AtlasReverseDetail::CopyLiftProperty(OldLift, NewLift, TEXT("mSnappedPassthroughs"));
			AtlasReverseDetail::CopyLiftProperty(OldLift, NewLift, TEXT("mIsBeltUsingInputRotation"));
		}
		else if (Plan.Kind == AtlasReverseDetail::EReverseKind::Belt)
		{
			if (TArray<FSplinePointData>* Spline = CastChecked<AFGBuildableConveyorBelt>(Plan.New)->GetMutableSplinePointData())
			{
				*Spline = Plan.Spline;
			}
		}
		if (const AFGBuildableConveyorBase* NewConveyor = Cast<AFGBuildableConveyorBase>(Plan.New))
		{
			// The new input is where the old output was, and the other way round.
			Plan.NewPorts = { NewConveyor->GetConnection1(), NewConveyor->GetConnection0() };
		}
	}

	// Paid before anything goes, now nothing else can stop it.
	if (!Cost.IsEmpty() && !Pay(World, Inventory, Cost))
	{
		UE_LOG(LogFactoryAtlas, Warning, TEXT("Reverse: couldn't take the whole cost of turning the splitters and mergers round"));
	}

	// The old run goes as the build gun dismantles it, with no refund: what was on it goes to the player.
	TArray<FInventoryStack> Items;
	for (AtlasReverseDetail::FReversePlan& Plan : Plans)
	{
		TArray<FInventoryStack> Held;
		FAtlasReverseAccess::HeldItems(Plan.Old, Held);
		Items.Append(Held);
	}
	const int32 HeldCount = Items.Num();
	for (AtlasReverseDetail::FReversePlan& Plan : Plans)
	{
		if (IsValid(Plan.Old) && !Plan.Old->IsActorBeingDestroyed())
		{
			IFGDismantleInterface::Execute_Dismantle(Plan.Old);
		}
	}

	AFGGameState* GameState = World->GetGameState<AFGGameState>();
	const auto Finish = [GameState](AtlasReverseDetail::FReversePlan& Plan)
	{
		Plan.New->FinishSpawning(Plan.Transform);
		Plan.bFinished = true;
		FFactoryCustomizationData Paint = Plan.Paint;
		if (Plan.Class != Plan.Old->GetClass() && GameState)
		{
			// The cached slot and pattern were worked out for the old class.
			Paint.Data.Reset();
			Paint.Initialize(GameState);
		}
		Plan.New->SetCustomizationData_Native(Paint, true);
		if (IsValid(Plan.Group) && !Plan.New->GetBlueprintProxy())
		{
			Plan.New->SetBlueprintProxy(Plan.Group);
			Plan.Group->RegisterBuildable(Plan.New);
		}
	};
	const auto Report = [&Result](const AtlasReverseDetail::FReversePlan& Plan)
	{
		if (!AtlasReverseDetail::LinedUp(Plan))
		{
			Result.Misplaced++;
			UE_LOG(LogFactoryAtlas, Warning, TEXT("Reverse: %s didn't come out with its ports where the old one had them"), *Plan.New->GetName());
		}
		switch (Plan.Kind)
		{
		case AtlasReverseDetail::EReverseKind::Belt: Result.Belts++; break;
		case AtlasReverseDetail::EReverseKind::Lift: Result.Lifts++; break;
		case AtlasReverseDetail::EReverseKind::Attachment: Result.Swapped++; Result.SettingsLost += Plan.bLosesSettings ? 1 : 0; break;
		}
	};
	const auto Join = [](UFGFactoryConnectionComponent* A, UFGFactoryConnectionComponent* B)
	{
		if (A && B && !A->IsConnected() && !B->IsConnected())
		{
			A->SetConnection(B);
		}
	};
	// The free port of the right way round in the same place as an end, if one is there and isn't the run's own.
	const auto FitAt = [&Plans](UFGFactoryConnectionComponent* Mine, const FVector& Where, const AtlasReverseDetail::FReverseEnd& End) -> UFGFactoryConnectionComponent*
	{
		UFGFactoryConnectionComponent* Fits = Mine && !Mine->IsConnected()
			? UFGFactoryConnectionComponent::FindCompatibleOverlappingConnections(Mine, Where, IsValid(End.Was) ? End.Was->GetOwner() : nullptr, 25.f)
			: nullptr;
		const bool bOurs = Fits && Plans.ContainsByPredicate([Fits](const AtlasReverseDetail::FReversePlan& Other) { return Other.New == Fits->GetOwner(); });
		return Fits && !bOurs && !Fits->IsConnected() && Mine->CanConnectTo(Fits) ? Fits : nullptr;
	};

	// Splitters and mergers first, finished on their own: their ports only exist once they are. They hold no conveyor
	// chain, so two joined straight to each other can be joined now too.
	for (AtlasReverseDetail::FReversePlan& Plan : Plans)
	{
		if (Plan.Kind == AtlasReverseDetail::EReverseKind::Attachment)
		{
			Finish(Plan);
			AtlasReverseDetail::FindAttachmentPorts(Plan);
			Report(Plan);
		}
	}
	for (const AtlasReverseDetail::FReverseEdge& Edge : Edges)
	{
		if (Plans[Edge.A].Kind == AtlasReverseDetail::EReverseKind::Attachment && Plans[Edge.B].Kind == AtlasReverseDetail::EReverseKind::Attachment)
		{
			Join(Plans[Edge.A].NewPorts[Edge.PortA], Plans[Edge.B].NewPorts[Edge.PortB]);
		}
	}

	// Then belts and lifts, each joined to whatever next to it is already finished before it is finished itself, as the
	// build gun joins a new belt to the end of an old one or to a splitter.
	for (int32 Index = 0; Index < Plans.Num(); Index++)
	{
		AtlasReverseDetail::FReversePlan& Plan = Plans[Index];
		if (Plan.Kind == AtlasReverseDetail::EReverseKind::Attachment)
		{
			continue;
		}
		for (const AtlasReverseDetail::FReverseEdge& Edge : Edges)
		{
			if (Edge.A == Index && Plans[Edge.B].bFinished)
			{
				Join(Plan.NewPorts[Edge.PortA], Plans[Edge.B].NewPorts[Edge.PortB]);
			}
			else if (Edge.B == Index && Plans[Edge.A].bFinished)
			{
				Join(Plan.NewPorts[Edge.PortB], Plans[Edge.A].NewPorts[Edge.PortA]);
			}
		}
		// An end can't stay on what it was on, which goes the other way, but may meet another port in the same place.
		for (const AtlasReverseDetail::FReverseEnd& End : Ends)
		{
			if (End.Plan != Index)
			{
				continue;
			}
			UFGFactoryConnectionComponent* Mine = Plan.NewPorts[End.Port];
			if (UFGFactoryConnectionComponent* Fits = FitAt(Mine, Plan.PortAt[End.Port], End))
			{
				Mine->SetConnection(Fits);
				continue;
			}
			Result.LooseFrom.AddUnique(AtlasReverseDetail::BuildingName(IsValid(End.Was) ? End.Was->GetOwner() : nullptr));
		}
		Finish(Plan);
		Report(Plan);
	}

	// A splitter or merger's own ends, joined only to what isn't a belt: a belt that is already running would have to be
	// taken out of its chain to be joined afterwards.
	for (const AtlasReverseDetail::FReverseEnd& End : Ends)
	{
		AtlasReverseDetail::FReversePlan& Plan = Plans[End.Plan];
		if (Plan.Kind != AtlasReverseDetail::EReverseKind::Attachment)
		{
			continue;
		}
		UFGFactoryConnectionComponent* Mine = Plan.NewPorts[End.Port];
		UFGFactoryConnectionComponent* Fits = FitAt(Mine, Plan.PortAt[End.Port], End);
		if (Fits && !Fits->GetOwner()->IsA<AFGBuildableConveyorBase>())
		{
			Mine->SetConnection(Fits);
			continue;
		}
		Result.LooseFrom.AddUnique(AtlasReverseDetail::BuildingName(IsValid(End.Was) ? End.Was->GetOwner() : nullptr));
	}

	for (const AtlasReverseDetail::FReverseHoleSlot& Slot : Holes)
	{
		UFGFactoryConnectionComponent* There = Plans[Slot.Plan].NewPorts.IsValidIndex(Slot.Port) ? Plans[Slot.Plan].NewPorts[Slot.Port] : nullptr;
		if (There && IsValid(Slot.Hole) && !Slot.Hole->IsActorBeingDestroyed())
		{
			if (Slot.bTop)
			{
				Slot.Hole->SetTopSnappedConnection(There);
			}
			else
			{
				Slot.Hole->SetBottomSnappedConnection(There);
			}
		}
	}

	// What was on the run and what the swaps gave back, into the inventory, and a crate by the player for what doesn't fit.
	for (const TPair<UClass*, int32>& Back : Returns)
	{
		Items.Add(FInventoryStack(Back.Value, TSubclassOf<UFGItemDescriptor>(Back.Key)));
	}
	if (!Costs.IsEmpty() || !Returns.IsEmpty())
	{
		Result.CostText = Costs.IsEmpty() ? TEXT("Gave back ") + AtlasReverseDetail::ListItems(Returns)
			: TEXT("Cost ") + AtlasReverseDetail::ListItems(Costs) + (Returns.IsEmpty() ? FString() : TEXT("; gave back ") + AtlasReverseDetail::ListItems(Returns));
	}
	TArray<FInventoryStack> Leftover;
	for (int32 Index = 0; Index < Items.Num(); Index++)
	{
		const FInventoryStack& Stack = Items[Index];
		if (!Stack.HasItems())
		{
			continue;
		}
		if (Index < HeldCount)
		{
			Result.bItemsReturned = true;
		}
		const int32 Added = Inventory->AddStack(Stack, true);
		if (Added < Stack.NumItems)
		{
			Leftover.Add(FInventoryStack(Stack.NumItems - Added, Stack.Item.GetItemClass()));
		}
	}
	if (!Leftover.IsEmpty())
	{
		FDismantleHelpers::DropRefundOnGroundNoActor(World, Player->GetActorLocation(), nullptr, Leftover, Player);
		Result.bOverflow = true;
	}
	for (const AtlasReverseDetail::FReversePlan& Plan : Plans)
	{
		Result.Built.Add(Plan.New);
	}
	Result.SeedIndex = Run.IndexOfByKey(Seed);
	UE_LOG(LogFactoryAtlas, Display, TEXT("Reverse: %d belts, %d lifts, %d splitters and mergers, %d ends loose, %d misplaced"),
		Result.Belts, Result.Lifts, Result.Swapped, Result.LooseFrom.Num(), Result.Misplaced);
	return Result;
}

// The map side: which run the selection is on, and asking for it to be turned round.

const UAtlasSubsystem::FReversePreview& UAtlasSubsystem::GetReversePreview() const
{
	AFGBuildable* Seed = bSelectedLightweight ? nullptr : Selected.Get();
	if (ReversePreview.Frame == GFrameCounter && ReversePreview.Seed == Seed)
	{
		return ReversePreview;
	}
	ReversePreview = FReversePreview();
	ReversePreview.Frame = GFrameCounter;
	ReversePreview.Seed = Seed;
	TArray<AFGBuildable*> Run;
	ReversePreview.bTooLong = IsValid(Seed) && !AtlasHost::TraceConveyorRun(Seed, true, Run, ReversePreview.Ends);
	for (AFGBuildable* Building : Run)
	{
		if (Building->IsA<AFGBuildableConveyorLift>())
		{
			ReversePreview.Lifts++;
		}
		else if (Building->IsA<AFGBuildableConveyorBase>())
		{
			ReversePreview.Belts++;
		}
		else if (Building->IsA<AFGBuildableAttachmentSplitter>() || Building->IsA<AFGBuildableSplitterSmart>())
		{
			ReversePreview.Splitters++;
		}
		else if (Building->IsA<AFGBuildableAttachmentMerger>() || Building->IsA<AFGBuildableMergerPriority>())
		{
			ReversePreview.Mergers++;
		}
		else
		{
			ReversePreview.OtherAttachments++;
		}
	}
	return ReversePreview;
}

void UAtlasSubsystem::ReverseSelected(bool bWholeRun)
{
	AFGBuildable* Seed = bSelectedLightweight ? nullptr : Selected.Get();
	if (!IsValid(Seed) || !Seed->IsA<AFGBuildableConveyorBase>())
	{
		ShowToast(FText::FromString(TEXT("Select a belt or lift to reverse.")), true);
		PlayClipboardSound(EClipboardSound::Error);
		return;
	}
	if (Upgrade.bRunning)
	{
		ShowToast(FText::FromString(TEXT("Wait for the upgrade to finish first.")), true);
		PlayClipboardSound(EClipboardSound::Error);
		return;
	}
	if (UAtlasRemoteCallObject* Host = CanAskHost() ? HostCalls() : nullptr)
	{
		Host->Server_ReverseConveyors(Seed, bWholeRun);
		ShowToast(FText::FromString(TEXT("Asked the host to reverse it.")));
		return;
	}
	if (!CanBuildBelts())
	{
		ShowCantBuild(TEXT("Belts can only be reversed from the map in single player, as the host, or by asking the host."));
		return;
	}
	const AtlasHost::FReverseResult Result = AtlasHost::ReverseConveyors(GetWorld(), BeltPlayer(), Seed, bWholeRun);
	const bool bFailed = !Result.Refused.IsEmpty();
	ShowToast(FText::FromString(Result.Describe()), bFailed || !Result.LooseFrom.IsEmpty() || Result.Misplaced > 0);
	PlayClipboardSound(bFailed ? EClipboardSound::Error : EClipboardSound::Paste);
	bPortsDirty = true;
	if (!bFailed)
	{
		// The panel stays on the belt it was opened on, now rebuilt.
		AFGBuildable* Replacement = Result.Built.IsValidIndex(Result.SeedIndex) ? Result.Built[Result.SeedIndex].Get() : nullptr;
		if (IsValid(Replacement))
		{
			Selected = Replacement;
			RefreshCustomizeOptions();
			SelectionVersion++;
		}
		else
		{
			ClearSelection();
		}
		if (Upgrade.bOpen)
		{
			TraceUpgrade();
		}
	}
}
