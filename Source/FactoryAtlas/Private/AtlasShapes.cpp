// Building silhouettes: each machine seen from straight above, so the map can draw its outline instead of a box.
//
// The first time a type appears, its meshes (the same ones its map size comes from) are put on a transient actor
// off the map's corner, visible to scene captures only, and captured top-down over exactly the type's map box.
// The capture's coverage becomes a ShapeInner-pixel mask in one cell of the shape atlas (see AtlasTypes.h), which
// the map material samples to cut each building's box to its outline. Nothing changes per frame: same instance
// count, same draw calls, one texture read per covered pixel.
//
// One step a frame: make the parts, capture, read back. Masks are cached by class path in Saved, so a type is
// only ever captured once per install.

#include "AtlasSubsystem.h"

#include "AtlasTypes.h"
#include "Components/SceneCaptureComponent2D.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/SceneCapture2D.h"
#include "Engine/StaticMesh.h"
#include "Engine/Texture2D.h"
#include "Engine/TextureRenderTarget2D.h"
#include "Engine/World.h"
#include "FactoryAtlas.h"
#include "HAL/FileManager.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#include "TextureResource.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"

using namespace Atlas;

namespace AtlasShapesDetail
{
	constexpr int32 Supersample = 2;
	constexpr int32 CapturePixels = ShapeInner * Supersample;
	constexpr int32 CacheMagic = 0x48535441; // "ATSH"
	constexpr int32 CacheVersion = 1;
	// Below this much coverage the capture found nothing to draw; above it the outline is the box anyway.
	constexpr float MinCoverage = 0.02f;
	constexpr float MaxCoverage = 0.97f;
	// Off the map's north-west corner, where nothing the player can see is near.
	const FVector HolderLocation(MapWestCm - 200000.0, MapNorthCm - 200000.0, 0.0);
	constexpr double AboveCm = 2000.0;

	FString CachePath()
	{
		return FPaths::ProjectSavedDir() / TEXT("FactoryAtlas") / TEXT("Shapes.bin");
	}

	/** Boxes everywhere else: foundations, walls, roofs and the like already are what they look like from above. */
	bool WantsShape(const FType& Type)
	{
		if (!Type.Class || Type.Kind != EKind::Box)
		{
			return false;
		}
		switch (Type.Category)
		{
		case ECategory::Foundations:
		case ECategory::Walls:
		case ECategory::Roofs:
		case ECategory::Structures:
			return false;
		default:
			return true;
		}
	}

	/** EncodeWorld turns a box whose Y side is the longer one a quarter turn, so the record's X is the long side. */
	bool IsTurned(const FType& Type)
	{
		return Type.Half.Y > Type.Half.X;
	}
}

namespace Atlas
{
	struct FShapeJob
	{
		TWeakObjectPtr<ASceneCapture2D> Capture;
		TStrongObjectPtr<UTextureRenderTarget2D> Target;
		TWeakObjectPtr<AActor> Holder;
		TArray<TWeakObjectPtr<UStaticMeshComponent>> Parts;
		int32 Type = INDEX_NONE;
		enum class EStage : uint8 { Idle, Built, Captured } Stage = EStage::Idle;
	};
}

UTexture2D* Atlas::MakeMaskAtlas(int32 Pixels, uint8 Fill)
{
	// Every mip filled before the resource is made; see MakeTexture in AtlasRealistic.cpp for why.
	UTexture2D* Texture = UTexture2D::CreateTransient(Pixels, Pixels, PF_G8);
	if (!Texture)
	{
		return nullptr;
	}
	FTexturePlatformData* Platform = Texture->GetPlatformData();
	for (int32 Mip = 0, Size = Pixels; Mip < ShapeMips; Mip++, Size /= 2)
	{
		FTexture2DMipMap* Level = Mip == 0 ? &Platform->Mips[0] : new FTexture2DMipMap(Size, Size, 1);
		if (Mip > 0)
		{
			Platform->Mips.Add(Level);
		}
		Level->BulkData.Lock(LOCK_READ_WRITE);
		FMemory::Memset(Level->BulkData.Realloc(int64(Size) * Size), Fill, int64(Size) * Size);
		Level->BulkData.Unlock();
	}
	Texture->SRGB = false;
	Texture->CompressionSettings = TC_Grayscale;
	Texture->Filter = TF_Trilinear;
	Texture->AddressX = TA_Clamp;
	Texture->AddressY = TA_Clamp;
	Texture->LODGroup = TEXTUREGROUP_UI;
	Texture->NeverStream = true;
	Texture->UpdateResource();
	return Texture;
}

void Atlas::WriteMaskCell(UTexture2D* Texture, int32 CellsPerRow, int32 Cell, const TArray<uint8>& Inner)
{
	if (!Texture || Inner.Num() != ShapeInner * ShapeInner)
	{
		return;
	}

	// The whole cell, border included, then each mip by averaging. Cells sit on a power-of-two grid, so a cell's
	// mips are the atlas's mips there.
	TArray<uint8> Level;
	Level.SetNumZeroed(ShapeCell * ShapeCell);
	for (int32 Y = 0; Y < ShapeInner; Y++)
	{
		FMemory::Memcpy(Level.GetData() + (Y + ShapePad) * ShapeCell + ShapePad, Inner.GetData() + Y * ShapeInner, ShapeInner);
	}

	const int32 CellX = Cell % CellsPerRow;
	const int32 CellY = Cell / CellsPerRow;
	for (int32 Mip = 0, Size = ShapeCell; Mip < ShapeMips; Mip++, Size /= 2)
	{
		if (Mip > 0)
		{
			TArray<uint8> Half;
			Half.SetNumUninitialized(Size * Size);
			const int32 Wide = Size * 2;
			for (int32 Y = 0; Y < Size; Y++)
			{
				for (int32 X = 0; X < Size; X++)
				{
					const uint8* In = Level.GetData() + Y * 2 * Wide + X * 2;
					Half[Y * Size + X] = uint8((int32(In[0]) + In[1] + In[Wide] + In[Wide + 1] + 2) / 4);
				}
			}
			Level = MoveTemp(Half);
		}

		FUpdateTextureRegion2D* Region = new FUpdateTextureRegion2D(CellX * Size, CellY * Size, 0, 0, Size, Size);
		uint8* Copy = static_cast<uint8*>(FMemory::Malloc(Level.Num()));
		FMemory::Memcpy(Copy, Level.GetData(), Level.Num());
		Texture->UpdateTextureRegions(Mip, 1, Region, Size, 1, Copy, [](uint8* Data, const FUpdateTextureRegion2D* UsedRegion)
		{
			FMemory::Free(Data);
			delete UsedRegion;
		});
	}
}

UTexture2D* UAtlasSubsystem::GetShapes()
{
	if (Shapes)
	{
		return Shapes;
	}

	// White is a plain box, so a type with no shape yet draws just as it did before.
	Shapes = MakeMaskAtlas(ShapeAtlasPixels, 0xFF);
	if (!Shapes)
	{
		return nullptr;
	}

	// Types that came before the atlas did.
	for (int32 i = 0; i < Types.Num(); i++)
	{
		QueueShape(i);
	}
	return Shapes;
}

void UAtlasSubsystem::QueueShape(int32 TypeId)
{
	using namespace AtlasShapesDetail;

	if (!Shapes || TypeId >= OverflowType || !Types.IsValidIndex(TypeId) || !WantsShape(Types[TypeId]))
	{
		return; // Without the atlas there's nothing to fill yet; GetShapes queues every type when it makes it.
	}
	if (!bShapeCacheLoaded)
	{
		LoadShapeCache();
	}
	if (const TArray<uint8>* Cached = ShapeCache.Find(Types[TypeId].Class->GetPathName()))
	{
		if (!Cached->IsEmpty())
		{
			WriteShapeCell(TypeId, *Cached);
		}
		return;
	}
	ShapeQueue.AddUnique(TypeId);
	if (!ShapeTicker.IsValid())
	{
		ShapeTicker = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateWeakLambda(this, [this](float DeltaSeconds)
		{
			return TickShapes(DeltaSeconds);
		}));
	}
}

void UAtlasSubsystem::WriteShapeCell(int32 TypeId, const TArray<uint8>& Inner)
{
	WriteMaskCell(Shapes, ShapeCellsPerRow, TypeId, Inner);
}

bool UAtlasSubsystem::TickShapes(float DeltaSeconds)
{
	using namespace AtlasShapesDetail;

	UWorld* World = GetWorld();
	if (!World || !World->HasBegunPlay())
	{
		return true; // Too early to spawn anything; try again next frame
	}
	if (!ShapeJob)
	{
		ShapeJob = MakeShared<FShapeJob>();
	}
	FShapeJob& J = *ShapeJob;

	if (!J.Capture.IsValid())
	{
		UTextureRenderTarget2D* Target = NewObject<UTextureRenderTarget2D>(GetTransientPackage());
		Target->ClearColor = FLinearColor(0.f, 0.f, 0.f, 1.f);
		Target->InitCustomFormat(CapturePixels, CapturePixels, PF_FloatRGBA, true);
		Target->UpdateResourceImmediate(true);
		J.Target.Reset(Target);

		FActorSpawnParameters Spawn;
		Spawn.ObjectFlags |= RF_Transient;
		Spawn.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
		ASceneCapture2D* CaptureActor = World->SpawnActor<ASceneCapture2D>(ASceneCapture2D::StaticClass(), FTransform::Identity, Spawn);
		USceneCaptureComponent2D* Capture = CaptureActor ? CaptureActor->GetCaptureComponent2D() : nullptr;
		AActor* Holder = World->SpawnActor<AActor>(AActor::StaticClass(), FTransform(HolderLocation), Spawn);
		if (!Capture || !Holder)
		{
			UE_LOG(LogFactoryAtlas, Warning, TEXT("Shapes: the scene capture could not be made; buildings stay boxes"));
			ShapeQueue.Reset();
			StopShapes();
			return false;
		}
		ConfigureTopDownCapture(*Capture, Target);
		J.Capture = CaptureActor;

		USceneComponent* Root = NewObject<USceneComponent>(Holder, TEXT("Root"));
		Holder->SetRootComponent(Root);
		Root->RegisterComponent();
		Root->SetWorldLocation(HolderLocation);
		J.Holder = Holder;
	}
	USceneCaptureComponent2D& Capture = *J.Capture->GetCaptureComponent2D();
	AActor& Holder = *J.Holder;

	const auto ClearParts = [&J]()
	{
		for (const TWeakObjectPtr<UStaticMeshComponent>& Part : J.Parts)
		{
			if (UStaticMeshComponent* Component = Part.Get())
			{
				Component->DestroyComponent();
			}
		}
		J.Parts.Reset();
	};

	switch (J.Stage)
	{
	case FShapeJob::EStage::Idle:
	{
		// Next type: its meshes on the holder, at the same places they sit on the building.
		if (ShapeQueue.IsEmpty())
		{
			if (bShapeCacheDirty)
			{
				SaveShapeCache();
				bShapeCacheDirty = false;
			}
			StopShapes();
			return false;
		}
		J.Type = ShapeQueue[0];
		ShapeQueue.RemoveAt(0);
		const FType& Type = Types[J.Type];
		ForEachTemplateMesh(Type.Class, [&J, &Holder](UStaticMesh* Mesh, const FTransform& Transform)
		{
			UStaticMeshComponent* Part = NewObject<UStaticMeshComponent>(&Holder);
			Part->SetMobility(EComponentMobility::Movable);
			Part->SetCollisionEnabled(ECollisionEnabled::NoCollision);
			Part->SetCastShadow(false);
			Part->bVisibleInSceneCaptureOnly = true; // Never in the player's own view
			Part->ForcedLodModel = 1;                // The finest level, for the outline
			Part->SetStaticMesh(Mesh);
			Part->SetupAttachment(Holder.GetRootComponent());
			Part->SetRelativeTransform(Transform);
			Part->RegisterComponent();
			J.Parts.Add(Part);
		});
		if (J.Parts.IsEmpty())
		{
			ShapeCache.Add(Type.Class->GetPathName(), TArray<uint8>());
			bShapeCacheDirty = true;
			return true;
		}
		J.Stage = FShapeJob::EStage::Built;
		return true;
	}

	case FShapeJob::EStage::Built:
	{
		// A frame later, so the parts are in the scene. The capture covers exactly the type's map box, stretched to
		// the square target: the material maps the box to the cell the same way.
		const FType& Type = Types[J.Type];
		const FVector Center = HolderLocation + Type.Center;
		const double HalfZ = FMath::Max(double(Type.HalfZCm), 100.0);
		const double Top = Center.Z + HalfZ + AboveCm;
		const double Depth = HalfZ * 2.0 + AboveCm * 2.0;
		Capture.SetWorldLocationAndRotation(FVector(Center.X, Center.Y, Top), FRotator(-90.0, -90.0, 0.0));
		Capture.ShowOnlyComponents.Reset();
		for (const TWeakObjectPtr<UStaticMeshComponent>& Part : J.Parts)
		{
			if (UStaticMeshComponent* Component = Part.Get())
			{
				Capture.ShowOnlyComponents.Add(Component);
			}
		}
		Capture.OrthoWidth = Type.Half.X * 2.f;
		Capture.CustomProjectionMatrix = FReversedZOrthoMatrix(double(Type.Half.X), double(Type.Half.Y), 1.0 / Depth, 0.0);
		Capture.CaptureScene();
		J.Stage = FShapeJob::EStage::Captured;
		return true;
	}

	case FShapeJob::EStage::Captured:
	{
		// Another frame later, so the GPU is done and the read back doesn't wait long.
		const FType& Type = Types[J.Type];
		TArray<FFloat16Color> Pixels;
		FTextureRenderTargetResource* Resource = J.Target->GameThread_GetRenderTargetResource();
		const bool bRead = Resource && Resource->ReadFloat16Pixels(Pixels) && Pixels.Num() == CapturePixels * CapturePixels;
		ClearParts();
		J.Stage = FShapeJob::EStage::Idle;
		if (!bRead)
		{
			UE_LOG(LogFactoryAtlas, Display, TEXT("Shapes: could not read the capture of %s"), *Type.Class->GetName());
			return true; // Not cached, so the next session tries again
		}

		// Averaged down to the mask, in the capture's own frame first: X along the actor's X, Y along its Y.
		TArray<float> Coverage;
		Coverage.SetNumZeroed(ShapeInner * ShapeInner);
		double Total = 0.0;
		for (int32 Y = 0; Y < ShapeInner; Y++)
		{
			for (int32 X = 0; X < ShapeInner; X++)
			{
				float Sum = 0.f;
				for (int32 SY = 0; SY < Supersample; SY++)
				{
					for (int32 SX = 0; SX < Supersample; SX++)
					{
						// The capture keeps the scene's alpha inverted: 1 where nothing was drawn.
						const float A = Pixels[(Y * Supersample + SY) * CapturePixels + X * Supersample + SX].A.GetFloat();
						Sum += 1.f - FMath::Clamp(FMath::IsFinite(A) ? A : 1.f, 0.f, 1.f);
					}
				}
				Coverage[Y * ShapeInner + X] = Sum / float(Supersample * Supersample);
				Total += Coverage[Y * ShapeInner + X];
			}
		}

		const float Filled = float(Total / (ShapeInner * ShapeInner));
		TArray<uint8> Inner;
		if (Filled >= MinCoverage && Filled <= MaxCoverage)
		{
			// Into the record's frame. A turned record's X is the actor's Y, and its Y the actor's -X.
			const bool bTurned = IsTurned(Type);
			Inner.SetNumUninitialized(ShapeInner * ShapeInner);
			for (int32 Y = 0; Y < ShapeInner; Y++)
			{
				for (int32 X = 0; X < ShapeInner; X++)
				{
					const int32 SourceX = bTurned ? ShapeInner - 1 - Y : X;
					const int32 SourceY = bTurned ? X : Y;
					Inner[Y * ShapeInner + X] = uint8(FMath::Clamp(FMath::RoundToInt32(Coverage[SourceY * ShapeInner + SourceX] * 255.f), 0, 255));
				}
			}
			WriteShapeCell(J.Type, Inner);
		}
		UE_LOG(LogFactoryAtlas, Verbose, TEXT("Shapes: %s covers %.0f%% of its box%s"), *Type.Class->GetName(), Filled * 100.f,
			Inner.IsEmpty() ? TEXT(", stays a box") : TEXT(""));
		ShapeCache.Add(Type.Class->GetPathName(), MoveTemp(Inner));
		bShapeCacheDirty = true;
		return true;
	}
	}
	return true;
}

void UAtlasSubsystem::StopShapes()
{
	if (ShapeTicker.IsValid())
	{
		FTSTicker::GetCoreTicker().RemoveTicker(ShapeTicker);
		ShapeTicker.Reset();
	}
	if (ShapeJob)
	{
		for (const TWeakObjectPtr<UStaticMeshComponent>& Part : ShapeJob->Parts)
		{
			if (UStaticMeshComponent* Component = Part.Get())
			{
				Component->DestroyComponent();
			}
		}
		if (AActor* Holder = ShapeJob->Holder.Get())
		{
			Holder->Destroy();
		}
		if (ASceneCapture2D* Capture = ShapeJob->Capture.Get())
		{
			Capture->Destroy();
		}
		// A type caught mid-capture goes back in the queue, in case capturing starts again.
		if (ShapeJob->Stage != FShapeJob::EStage::Idle && ShapeJob->Type != INDEX_NONE)
		{
			ShapeQueue.Insert(ShapeJob->Type, 0);
		}
		ShapeJob.Reset();
	}
	if (bShapeCacheDirty)
	{
		SaveShapeCache();
		bShapeCacheDirty = false;
	}
}

void UAtlasSubsystem::LoadShapeCache()
{
	using namespace AtlasShapesDetail;

	bShapeCacheLoaded = true;
	TArray<uint8> Bytes;
	if (!FFileHelper::LoadFileToArray(Bytes, *CachePath(), FILEREAD_Silent))
	{
		return;
	}
	FMemoryReader Reader(Bytes);
	int32 Magic = 0, Version = 0, Size = 0, Count = 0;
	Reader << Magic << Version << Size << Count;
	if (Magic != CacheMagic || Version != CacheVersion || Size != ShapeInner || Count < 0)
	{
		UE_LOG(LogFactoryAtlas, Display, TEXT("Shapes: the cache is from another version; capturing again"));
		return;
	}
	for (int32 i = 0; i < Count && !Reader.IsError(); i++)
	{
		FString Path;
		TArray<uint8> Inner;
		Reader << Path << Inner;
		if (!Reader.IsError() && (Inner.IsEmpty() || Inner.Num() == ShapeInner * ShapeInner))
		{
			ShapeCache.Add(MoveTemp(Path), MoveTemp(Inner));
		}
	}
}

void UAtlasSubsystem::SaveShapeCache() const
{
	using namespace AtlasShapesDetail;

	TArray<uint8> Bytes;
	FMemoryWriter Writer(Bytes);
	int32 Magic = CacheMagic, Version = CacheVersion, Size = ShapeInner, Count = ShapeCache.Num();
	Writer << Magic << Version << Size << Count;
	for (const TPair<FString, TArray<uint8>>& Pair : ShapeCache)
	{
		FString Path = Pair.Key;
		TArray<uint8> Inner = Pair.Value;
		Writer << Path << Inner;
	}
	if (!FFileHelper::SaveArrayToFile(Bytes, *CachePath()))
	{
		UE_LOG(LogFactoryAtlas, Warning, TEXT("Shapes: could not write %s"), *CachePath());
	}
}
