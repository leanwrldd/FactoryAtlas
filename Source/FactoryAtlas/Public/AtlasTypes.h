#pragma once

#include "CoreMinimal.h"

class UWorld;

/**
 * One shape on the map is four floats. Every field below is an integer that fits in 24 bits, so a float
 * carries it exactly and the material can read it back with power-of-two floor and fmod:
 *
 *   X    x:17 zHigh:7       map position, about 5.7 cm a step, and the top of the height
 *   Y    y:17 zLow:7        height: 14 bits at 25 cm a step, starting at -200 m
 *   Z    halfX:11 halfY:9 paintHigh:4    half size in decimetres, the long side is always X
 *   W    angle:10 type:10 paintLow:4     paint is an index into the paint palette, 0 means unpainted
 *
 * A record depends only on the building it came from, which is why removal can rebuild the record and look
 * for it instead of keeping per-building handles. Paint bits are ignored in that comparison.
 */
namespace Atlas
{
	// The stock map's bounds, the ones Cartograph worked out from SCIM.
	constexpr double StockMapWestCm = -324698.832031;
	constexpr double StockMapNorthCm = -375000.0;
	constexpr double StockMapWidthCm = 750000.664062;
	constexpr double StockMapHeightCm = 750000.0;

	// The world rectangle map UV 0..1 covers. The stock map's until UpdateMapBounds reads the level's own from its
	// minimap capture actor, which is what the game's map is drawn from, so another map lines up with the game's.
	// A map turned or mirrored by its capture has a negative width or height: West and North are then the corner UV 0
	// lands on, not the west or north edge, and U = (X - West) / Width still holds. MapWidthMetres is always positive.
	inline double MapWestCm = StockMapWestCm;
	inline double MapNorthCm = StockMapNorthCm;
	inline double MapWidthCm = StockMapWidthCm;
	inline double MapHeightCm = StockMapHeightCm;
	inline float MapWidthMetres = 7500.f;

	/** A world yaw as the map shows it, for a map whose axes may run backwards. Its own inverse. */
	inline float MapAngle(float WorldRadians)
	{
		if (MapWidthCm > 0.0 && MapHeightCm > 0.0)
		{
			return WorldRadians;
		}
		float Sin, Cos;
		FMath::SinCos(&Sin, &Cos, WorldRadians);
		return FMath::Atan2(MapHeightCm < 0.0 ? -Sin : Sin, MapWidthCm < 0.0 ? -Cos : Cos);
	}
	// False on any other map: the realistic imagery is the stock map's and would cover the wrong ground.
	inline bool bStockMap = true;

	/**
	 * Reads the world's map bounds. True when they changed, so anything placed with the old ones is stale. Quiet logs
	 * only a change, for the checks that repeat.
	 */
	bool UpdateMapBounds(const ::UWorld* World, bool bQuiet = false);

	constexpr int32 GridSize = 32;
	constexpr int32 GridCells = GridSize * GridSize;

	constexpr int32 PositionMax = 131071;
	constexpr double ZBaseCm = 20000.0;
	constexpr double ZStepCm = 25.0;
	constexpr int32 ZMaxValue = 16383;

	// The height filter's ends. A filter reaching both shows every height, so new buildings out of range still show.
	constexpr float HeightFilterMinMetres = -200.f;
	constexpr float HeightFilterMaxMetres = 3895.f;
	constexpr int32 HalfXMax = 2047;
	constexpr int32 HalfYMax = 511;

	constexpr int32 MaxTypes = 1024;
	constexpr int32 HighlightType = 1023; // Always drawn, in the accent colour
	constexpr int32 RadiationType = 1021; // A soft circle, sizes in 40 cm steps instead of 10 cm
	// Markers are dots whose size is in pixels. They ignore the height filter and paint mode, and their
	// paint bits carry flags instead: bit 0 draws the dot hollow (an occupied node).
	constexpr int32 AnyMarkerFirst = 981;
	constexpr int32 ResourceFirst = 990;  // One per resource and node kind, handed out as they are found
	constexpr int32 ResourceLast = 1009;
	constexpr int32 SporeFlowerType = 1010;
	constexpr int32 GasPillarType = 1011;
	constexpr int32 MarkerFirst = 1012;   // Collectibles, 1012 to 1017
	constexpr int32 MarkerLast = 1017;
	constexpr int32 OverflowType = 980;   // Shared once a game has more building types than this
	// Status light colours live in palette slots no building or marker uses, one per status code: slot 980 + code.
	// A status record is its building's own record with the paint bits holding the code, drawn by a second
	// instance of the map material (StatusMode 1) as a dot in the building's corner. See create_assets.py.
	constexpr int32 StatusColorFirst = 981;
	constexpr int32 StatusDotPixels = 5;
	// Buildings in the way of a measure tool copy, drawn in red over the map.
	constexpr int32 BlockedType = 1018;
	/**
	 * A foundation's pattern, drawn over it. The record is a square on the foundation, one height step above it so
	 * the cell's height order puts it on its foundation and under whatever stands there. Its paint bits hold a cell
	 * of the pattern atlas instead of a paint, and its palette slot holds the colour the pattern is drawn in. Unlike
	 * the other types above 980 it keeps the height filter. It is not a building: nothing picks, counts or exports it.
	 */
	constexpr int32 PatternType = 1019;

	/**
	 * Pattern masks: the same cell layout as the shape atlas below (ShapeCell, ShapePad, ShapeInner), on a smaller
	 * sheet. One cell per pattern and quarter turn in use, handed out as they appear; cell 0 means no pattern. The
	 * material reads it in create_assets.py; the numbers there must match these.
	 */
	constexpr int32 PatternCellsPerRow = 16;
	constexpr int32 PatternAtlasPixels = 64 * PatternCellsPerRow;
	constexpr int32 MaxPatternCells = PatternCellsPerRow * PatternCellsPerRow;

	/**
	 * Building silhouettes: one cell of the shape atlas per type, cell index = type id, row by row. A cell is a
	 * mask of the building seen from above, ShapeInner pixels a side inside an empty border of ShapePad, laid out
	 * in the record's own frame (X along the record's long side). A cell left white draws as a plain box.
	 * The material reads it in create_assets.py; the numbers there must match these.
	 */
	constexpr int32 ShapeCell = 64;
	constexpr int32 ShapePad = 4;
	constexpr int32 ShapeInner = ShapeCell - ShapePad * 2;
	constexpr int32 ShapeCellsPerRow = 32;
	constexpr int32 ShapeAtlasPixels = ShapeCell * ShapeCellsPerRow;
	constexpr int32 ShapeMips = 4; // Enough for the material, which clamps to mip 2 so cells don't bleed
	static_assert(PatternAtlasPixels == ShapeCell * PatternCellsPerRow, "Pattern cells are shape cells");

	/** The game's production indicator, as a status light shows it. 0 means no light. */
	enum class EStatusLight : uint8 { None = 0, Producing = 1, Overclocked = 2, Standby = 3, Error = 4, Count };

	inline const TCHAR* StatusLightName(EStatusLight Status)
	{
		static const TCHAR* Names[] = { TEXT("None"), TEXT("Producing"), TEXT("Producing, overclocked"), TEXT("Standby"), TEXT("Error") };
		return Names[FMath::Min(int32(Status), int32(EStatusLight::Count) - 1)];
	}

	inline FColor StatusLightColor(EStatusLight Status)
	{
		static const FColor Colors[] = { FColor(150, 155, 165), FColor(74, 222, 128), FColor(192, 132, 252), FColor(250, 204, 21), FColor(248, 113, 113) };
		return Colors[FMath::Min(int32(Status), int32(EStatusLight::Count) - 1)];
	}

	enum class EFeature : uint8 { ResourceNodes, ResourceWells, SporeFlowers, GasPillars, Count };

	/**
	 * Where the map is drawn: the game's own map screen, or the separate map window. Each keeps its own hover,
	 * pointer-over-panel and selection anchor, so one never clears or moves the other's.
	 */
	enum class EView : uint8 { Game, Window, Count };

	inline const TCHAR* FeatureName(EFeature Feature)
	{
		static const TCHAR* Names[] = { TEXT("Resource nodes"), TEXT("Resource wells"), TEXT("Spore flowers"), TEXT("Gas pillars") };
		return Names[int32(Feature)];
	}

	/** Colours for resources by descriptor name; anything else gets a colour from its name. */
	inline FColor ResourceColor(const FString& DescriptorName)
	{
		static const TPair<const TCHAR*, FColor> Known[] = {
			{ TEXT("OreIron"), FColor(180, 120, 110) }, { TEXT("OreCopper"), FColor(230, 120, 60) }, { TEXT("Stone"), FColor(220, 210, 180) },
			{ TEXT("Coal"), FColor(70, 70, 80) }, { TEXT("OreGold"), FColor(240, 200, 60) }, { TEXT("RawQuartz"), FColor(240, 140, 200) },
			{ TEXT("Sulfur"), FColor(230, 230, 60) }, { TEXT("OreBauxite"), FColor(200, 90, 70) }, { TEXT("OreUranium"), FColor(90, 230, 60) },
			{ TEXT("SAM"), FColor(160, 70, 230) }, { TEXT("LiquidOil"), FColor(40, 30, 50) }, { TEXT("NitrogenGas"), FColor(170, 200, 230) },
			{ TEXT("Water"), FColor(60, 140, 240) }, { TEXT("Geyser"), FColor(240, 90, 40) },
		};
		for (const TPair<const TCHAR*, FColor>& Entry : Known)
		{
			if (DescriptorName.Contains(Entry.Key))
			{
				return Entry.Value;
			}
		}
		const uint32 Hash = GetTypeHash(DescriptorName);
		return FColor(uint8(80 + Hash % 160), uint8(80 + (Hash >> 8) % 160), uint8(80 + (Hash >> 16) % 160));
	}
	constexpr float RadiationSizeScale = 4.f;
	constexpr int32 MarkerRadiusPixels = 6;

	enum class ECollectible : uint8 { Somersloop, MercerSphere, HardDrive, PowerSlug, Count };

	/** Marker types: one per collectible, plus two extra slug tiers. */
	enum EMarker : int32
	{
		MarkerSomersloop = MarkerFirst, MarkerMercerSphere, MarkerHardDrive, MarkerSlugBlue, MarkerSlugYellow, MarkerSlugPurple
	};

	inline const TCHAR* CollectibleName(ECollectible Kind)
	{
		static const TCHAR* Names[] = { TEXT("Somersloops"), TEXT("Mercer Spheres"), TEXT("Hard Drives"), TEXT("Power Slugs") };
		return Names[int32(Kind)];
	}

	inline ECollectible CollectibleOfMarker(int32 Marker)
	{
		return Marker >= MarkerSlugBlue ? ECollectible::PowerSlug : ECollectible(Marker - MarkerFirst);
	}

	inline const TCHAR* MarkerName(int32 Marker)
	{
		static const TCHAR* Names[] = { TEXT("Somersloop"), TEXT("Mercer Sphere"), TEXT("Hard Drive"), TEXT("Blue Power Slug"), TEXT("Yellow Power Slug"), TEXT("Purple Power Slug") };
		return Names[Marker - MarkerFirst];
	}

	inline FColor MarkerColor(int32 Marker)
	{
		static const FColor Colors[] = { FColor(235, 70, 70), FColor(170, 90, 255), FColor(255, 214, 60), FColor(70, 170, 255), FColor(255, 220, 70), FColor(200, 90, 255) };
		return Colors[Marker - MarkerFirst];
	}
	constexpr int32 MaxPaints = 256;

	enum class ECategory : uint8
	{
		Foundations, Walls, Roofs, Structures, Belts, Lifts, Pipes, Hypertubes, Rails, Paths,
		Production, Extraction, Generators, PowerLines, Logistics, Storage, Stations, Signs, RoadMaker, Other,
		Count
	};

	inline const TCHAR* CategoryName(ECategory Category)
	{
		static const TCHAR* Names[] = {
			TEXT("Foundations"), TEXT("Walls"), TEXT("Roofs"), TEXT("Structures"), TEXT("Conveyor Belts"), TEXT("Conveyor Lifts"),
			TEXT("Pipelines"), TEXT("Hypertubes"), TEXT("Railways"), TEXT("Roads and Paths"), TEXT("Production"), TEXT("Extraction"),
			TEXT("Power Generation"), TEXT("Power Lines"), TEXT("Logistics"), TEXT("Storage"), TEXT("Stations"), TEXT("Signs and Decor"), TEXT("Road Maker"), TEXT("Other"),
		};
		static_assert(UE_ARRAY_COUNT(Names) == int32(ECategory::Count), "A name per category");
		return Names[int32(Category)];
	}

	inline FColor CategoryColor(ECategory Category)
	{
		static const FColor Colors[] = {
			FColor(92, 98, 108), FColor(122, 128, 138), FColor(108, 112, 124), FColor(140, 138, 130), FColor(255, 158, 41), FColor(255, 204, 76),
			FColor(51, 184, 242), FColor(184, 107, 255), FColor(184, 173, 153), FColor(150, 150, 165), FColor(71, 217, 122), FColor(242, 89, 89),
			FColor(255, 219, 51), FColor(255, 242, 140), FColor(242, 140, 140), FColor(214, 150, 95), FColor(64, 230, 217), FColor(240, 120, 200), FColor(112, 122, 142), FColor(204, 204, 204),
		};
		static_assert(UE_ARRAY_COUNT(Colors) == int32(ECategory::Count), "A colour per category");
		return Colors[int32(Category)];
	}

	inline FVector4f Encode(int32 X, int32 Y, int32 Z, int32 HalfX, int32 HalfY, int32 Angle, int32 Type, int32 Paint)
	{
		return FVector4f(
			float((X << 7) | (Z >> 7)),
			float((Y << 7) | (Z & 127)),
			float((HalfX << 13) | (HalfY << 4) | (Paint >> 4)),
			float((Angle << 14) | (Type << 4) | (Paint & 15)));
	}

	/** Returns false when the point is off the map. */
	inline bool EncodeWorld(const FVector& Center, float HalfXCm, float HalfYCm, float Radians, int32 Type, int32 Paint, FVector4f& Out)
	{
		const double U = (Center.X - MapWestCm) / MapWidthCm;
		const double V = (Center.Y - MapNorthCm) / MapHeightCm;
		if (U < 0.0 || U > 1.0 || V < 0.0 || V > 1.0)
		{
			return false;
		}

		Radians = MapAngle(Radians);
		if (HalfYCm > HalfXCm)
		{
			Swap(HalfXCm, HalfYCm);
			Radians += UE_HALF_PI;
		}

		float Turns = FMath::Fmod(Radians / UE_TWO_PI, 1.f);
		if (Turns < 0.f)
		{
			Turns += 1.f;
		}

		Out = Encode(
			FMath::RoundToInt32(U * PositionMax),
			FMath::RoundToInt32(V * PositionMax),
			FMath::Clamp(FMath::RoundToInt32((Center.Z + ZBaseCm) / ZStepCm), 0, ZMaxValue),
			FMath::Clamp(FMath::RoundToInt32(HalfXCm / 10.f), 1, HalfXMax),
			FMath::Clamp(FMath::RoundToInt32(HalfYCm / 10.f), 1, HalfYMax),
			FMath::Min(FMath::FloorToInt32(Turns * 1024.f), 1023),
			Type,
			Paint);
		return true;
	}

	struct FDecoded
	{
		int32 X, Y, Z, HalfX, HalfY, Angle, Type, Paint;

		explicit FDecoded(const FVector4f& R)
		{
			const int32 A = int32(R.X), B = int32(R.Y), C = int32(R.Z), D = int32(R.W);
			X = A >> 7;
			Y = B >> 7;
			Z = ((A & 127) << 7) | (B & 127);
			HalfX = C >> 13;
			HalfY = (C >> 4) & 511;
			Angle = D >> 14;
			Type = (D >> 4) & 1023;
			Paint = ((C & 15) << 4) | (D & 15);
		}
	};

	/**
	 * A building's record redrawn as an overlay: the hover highlight, the selection, a blocked or marked building.
	 * Overlay types ignore the height filter, so their height bits carry the building's own type instead, which
	 * the material uses to give the overlay the building's silhouette.
	 */
	inline FVector4f AsOverlay(const FDecoded& Source, int32 OverlayType)
	{
		return Encode(Source.X, Source.Y, Source.Type, Source.HalfX, Source.HalfY, Source.Angle, OverlayType, 0);
	}

	inline int32 DecodeZ(const FVector4f& R)
	{
		return ((int32(R.X) & 127) << 7) | (int32(R.Y) & 127);
	}

	inline int32 CellOf(const FVector4f& R)
	{
		const int32 CellX = FMath::Min((int32(R.X) >> 7) * GridSize / (PositionMax + 1), GridSize - 1);
		const int32 CellY = FMath::Min((int32(R.Y) >> 7) * GridSize / (PositionMax + 1), GridSize - 1);
		return CellY * GridSize + CellX;
	}

	/** The same record with other paint bits; a status record carries its status code there. */
	inline FVector4f WithPaint(const FVector4f& R, int32 Paint)
	{
		return FVector4f(R.X, R.Y, float((int32(R.Z) & ~15) | ((Paint >> 4) & 15)), float((int32(R.W) & ~15) | (Paint & 15)));
	}

	/** True when two records are the same building, whatever its paint. */
	inline bool SameBuilding(const FVector4f& A, const FVector4f& B)
	{
		return A.X == B.X && A.Y == B.Y && (int32(A.Z) & ~15) == (int32(B.Z) & ~15) && (int32(A.W) & ~15) == (int32(B.W) & ~15);
	}

	inline float ZToMetres(int32 Z)
	{
		return float((Z * ZStepCm - ZBaseCm) / 100.0);
	}

	inline int32 MetresToZ(float Metres)
	{
		return FMath::Clamp(FMath::RoundToInt32((Metres * 100.0 + ZBaseCm) / ZStepCm), 0, ZMaxValue);
	}
}
