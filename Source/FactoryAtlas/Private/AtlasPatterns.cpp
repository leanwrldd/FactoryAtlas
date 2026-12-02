// Foundation patterns: the pattern painted on a foundation, drawn over it on the map.
//
// Each patterned foundation gets a second record of type PatternType (see AtlasTypes.h), a square on its top that
// sits in the map's own height order, so a floor above or a machine standing on it still covers it. Its paint bits
// name a cell of the pattern atlas, a one-channel mask the map material draws in the pattern colour.
//
// A cell is one pattern at one quarter turn. The mask comes from the pattern's icon: drawn into a render target,
// read back and averaged down to ShapeInner pixels, once per pattern, then turned for each turn in use. That
// happens on a ticker rather than where the cell is handed out, which can be in the middle of painting the map.

#include "AtlasSubsystem.h"

#include "AtlasTypes.h"
#include "Engine/Canvas.h"
#include "Engine/Texture2D.h"
#include "Engine/TextureRenderTarget2D.h"
#include "Engine/World.h"
#include "FactoryAtlas.h"
#include "FGFactoryColoringTypes.h"
#include "Kismet/KismetRenderingLibrary.h"
#include "TextureResource.h"

using namespace Atlas;

namespace AtlasPatternsDetail
{
	// The icon is drawn this many times the mask's size and averaged down, so thin lines keep their weight.
	constexpr int32 Supersample = 4;
	constexpr int32 DrawPixels = ShapeInner * Supersample;
	// Icons read back per tick. Each read waits for the GPU, so they are spread out.
	constexpr int32 ReadsPerTick = 2;

	/** The "no pattern" pattern the paint gun applies to take one off. */
	bool IsRemover(const UClass* Desc)
	{
		return Desc->GetName().Contains(TEXT("Remover"));
	}

	/** Turns a mask clockwise as the map shows it (X east, Y south), a quarter turn per step. */
	TArray<uint8> Turn(const TArray<uint8>& Mask, int32 Turns)
	{
		TArray<uint8> Out = Mask;
		for (int32 Step = 0; Step < (Turns & 3); Step++)
		{
			TArray<uint8> Next;
			Next.SetNumUninitialized(Out.Num());
			for (int32 Y = 0; Y < ShapeInner; Y++)
			{
				for (int32 X = 0; X < ShapeInner; X++)
				{
					Next[X * ShapeInner + (ShapeInner - 1 - Y)] = Out[Y * ShapeInner + X];
				}
			}
			Out = MoveTemp(Next);
		}
		return Out;
	}
}

UTexture2D* UAtlasSubsystem::GetPatterns()
{
	if (!Patterns)
	{
		Patterns = MakeMaskAtlas(PatternAtlasPixels, 0); // Empty: a cell not drawn yet shows nothing
	}
	return Patterns;
}

int32 UAtlasSubsystem::PatternCellFor(const FFactoryCustomizationData& Data)
{
	using namespace AtlasPatternsDetail;

	return PatternCellForKey(Data.PatternDesc.Get(), Data.PatternRotation & 3);
}

int32 UAtlasSubsystem::PatternCellForKey(UClass* Desc, uint8 Turns)
{
	using namespace AtlasPatternsDetail;

	if (!Desc)
	{
		return 0;
	}
	Turns &= 3;
	const TPair<UClass*, uint8> Key(Desc, Turns);
	if (const int32* Found = PatternCells.Find(Key))
	{
		return *Found;
	}

	int32 Cell = 0;
	if (IsRemover(Desc))
	{
		// No pattern
	}
	else if (PatternCellsUsed + 1 < MaxPatternCells)
	{
		Cell = ++PatternCellsUsed;
		PatternQueue.Add({ Desc, Turns, Cell });
		if (!PatternTicker.IsValid())
		{
			PatternTicker = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateWeakLambda(this, [this](float)
			{
				return TickPatterns();
			}));
		}
	}
	else
	{
		UE_LOG(LogFactoryAtlas, Warning, TEXT("Patterns: every atlas cell is in use, so %s turned %d is not drawn"), *Desc->GetName(), int32(Turns));
	}
	PatternCells.Add(Key, Cell);
	return Cell;
}

bool UAtlasSubsystem::TickPatterns()
{
	using namespace AtlasPatternsDetail;

	UWorld* World = GetWorld();
	if (!World || !World->HasBegunPlay())
	{
		return true; // Too early to draw anything; try again next frame
	}
	UTexture2D* Sheet = GetPatterns();
	int32 Reads = 0;
	while (Sheet && !PatternQueue.IsEmpty() && Reads < ReadsPerTick)
	{
		const FPatternCellJob Next = PatternQueue[0];
		PatternQueue.RemoveAt(0, EAllowShrinking::No);
		UClass* Desc = Next.Desc.Get();
		if (!Desc)
		{
			continue;
		}
		const TArray<uint8>* Mask = PatternMasks.Find(Desc);
		if (!Mask)
		{
			Mask = &PatternMasks.Add(Desc, ReadPatternMask(Desc));
			Reads++;
		}
		if (!Mask->IsEmpty())
		{
			WritePatternCell(Next.Cell, Turn(*Mask, Next.Turns));
		}
	}
	if (!Sheet || PatternQueue.IsEmpty())
	{
		PatternQueue.Reset();
		PatternTicker.Reset();
		return false;
	}
	return true;
}

void UAtlasSubsystem::StopPatterns()
{
	if (PatternTicker.IsValid())
	{
		FTSTicker::GetCoreTicker().RemoveTicker(PatternTicker);
		PatternTicker.Reset();
	}
	PatternQueue.Reset();
}

TArray<uint8> UAtlasSubsystem::ReadPatternMask(UClass* Desc)
{
	using namespace AtlasPatternsDetail;

	TArray<uint8> Mask;
	UWorld* World = GetWorld();
	const UFGFactoryCustomizationDescriptor* Default = GetDefault<UFGFactoryCustomizationDescriptor>(Desc);
	UTexture2D* Icon = Default ? Default->GetIcon() : nullptr;
	if (!World || !Icon)
	{
		UE_LOG(LogFactoryAtlas, Display, TEXT("Patterns: %s has no icon to draw"), *Desc->GetName());
		return Mask;
	}
	// Icons can stream; the full one is wanted, not whatever low mip happens to be in.
	Icon->SetForceMipLevelsToBeResident(30.f);
	Icon->WaitForStreaming();

	if (!PatternTarget)
	{
		PatternTarget = NewObject<UTextureRenderTarget2D>(this);
		PatternTarget->ClearColor = FLinearColor::Transparent;
		PatternTarget->InitCustomFormat(DrawPixels, DrawPixels, PF_B8G8R8A8, true);
		PatternTarget->UpdateResourceImmediate(true);
	}
	UKismetRenderingLibrary::ClearRenderTarget2D(World, PatternTarget, FLinearColor::Transparent);

	UCanvas* Canvas = nullptr;
	FVector2D Size;
	FDrawToRenderTargetContext Context;
	UKismetRenderingLibrary::BeginDrawCanvasToRenderTarget(World, PatternTarget, Canvas, Size, Context);
	if (!Canvas)
	{
		return Mask;
	}
	// Opaque: the icon's own alpha is written as it is, not blended into the cleared target's.
	Canvas->K2_DrawTexture(Icon, FVector2D::ZeroVector, Size, FVector2D::ZeroVector, FVector2D::UnitVector, FLinearColor::White, BLEND_Opaque);
	UKismetRenderingLibrary::EndDrawCanvasToRenderTarget(World, Context);

	TArray<FColor> Pixels;
	FTextureRenderTargetResource* Resource = PatternTarget->GameThread_GetRenderTargetResource();
	if (!Resource || !Resource->ReadPixels(Pixels) || Pixels.Num() != DrawPixels * DrawPixels)
	{
		UE_LOG(LogFactoryAtlas, Display, TEXT("Patterns: could not read the icon of %s"), *Desc->GetName());
		return Mask;
	}

	// The ink of each pixel. An icon that is a drawing on nothing has it in its alpha, whatever its colour. One
	// that is a drawing on a tile has it in how far each pixel is from the tile's own shade, taken from the border.
	int32 Clear = 0;
	for (const FColor& Pixel : Pixels)
	{
		Clear += Pixel.A < 128 ? 1 : 0;
	}
	const bool bOnNothing = Clear > Pixels.Num() / 20;

	TArray<float> Ink;
	Ink.SetNumUninitialized(Pixels.Num());
	for (int32 i = 0; i < Pixels.Num(); i++)
	{
		const FColor& Pixel = Pixels[i];
		Ink[i] = bOnNothing ? Pixel.A / 255.f : (0.2126f * Pixel.R + 0.7152f * Pixel.G + 0.0722f * Pixel.B) / 255.f;
	}
	if (!bOnNothing)
	{
		TArray<float> Border;
		const int32 Ring = Supersample * 2;
		for (int32 Y = 0; Y < DrawPixels; Y++)
		{
			for (int32 X = 0; X < DrawPixels; X++)
			{
				if (X < Ring || Y < Ring || X >= DrawPixels - Ring || Y >= DrawPixels - Ring)
				{
					Border.Add(Ink[Y * DrawPixels + X]);
				}
			}
		}
		Border.Sort();
		const float Tile = Border[Border.Num() / 2];
		// A dark drawing on a light tile is turned over, so the drawing is always what shows.
		const bool bDarkInk = Tile > 0.5f;
		const float Range = FMath::Max(bDarkInk ? Tile : 1.f - Tile, 0.25f);
		for (float& Value : Ink)
		{
			Value = FMath::Clamp((bDarkInk ? Tile - Value : Value - Tile) / Range, 0.f, 1.f);
		}
	}

	Mask.SetNumUninitialized(ShapeInner * ShapeInner);
	float Total = 0.f;
	for (int32 Y = 0; Y < ShapeInner; Y++)
	{
		for (int32 X = 0; X < ShapeInner; X++)
		{
			float Sum = 0.f;
			for (int32 SY = 0; SY < Supersample; SY++)
			{
				for (int32 SX = 0; SX < Supersample; SX++)
				{
					Sum += Ink[(Y * Supersample + SY) * DrawPixels + X * Supersample + SX];
				}
			}
			const float Value = Sum / (Supersample * Supersample);
			Total += Value;
			Mask[Y * ShapeInner + X] = uint8(FMath::RoundToInt32(Value * 255.f));
		}
	}
	UE_LOG(LogFactoryAtlas, Display, TEXT("Patterns: %s drawn from %s (%s, %.0f%% ink)"), *Desc->GetName(), *Icon->GetName(),
		bOnNothing ? TEXT("alpha") : TEXT("shade"), Total / (ShapeInner * ShapeInner) * 100.f);
	return Mask;
}

void UAtlasSubsystem::WritePatternCell(int32 Cell, const TArray<uint8>& Inner)
{
	WriteMaskCell(Patterns, PatternCellsPerRow, Cell, Inner);
}
