// The minimap: a square of the Atlas map in a corner of the game's screen, centred on the player, north up.
//
// One widget over the whole game viewport, under the game's own HUD and menus, taking no input. The map part is
// drawn by its own FAtlasMapPainter in minimal mode, which draws only the grid cells in view and re-sends only a
// changed cell (see FAtlasMapPainter::FChunk), so a frame costs a few dozen instanced draws. The player marker,
// north, the scale bar and the frame are drawn over it.
//
// It is drawn straight to the screen, not through a retainer (an offscreen image redrawn only on movement): the
// retainer's image came out faded, and drawn over the marker and scale bar, in game.
//
// It hides while the game's map is open, while a menu has the mouse, while the HUD is hidden, and when turned
// off in Mods > Atlas.

#include "AtlasMinimap.h"

#include "AtlasMapPainter.h"
#include "AtlasMapWindow.h"
#include "AtlasRealistic.h"
#include "AtlasSubsystem.h"
#include "AtlasTypes.h"
#include "FactoryAtlas.h"
#include "Brushes/SlateColorBrush.h"
#include "Brushes/SlateRoundedBoxBrush.h"
#include "Engine/GameViewportClient.h"
#include "Engine/World.h"
#include "Fonts/FontMeasure.h"
#include "Framework/Application/SlateApplication.h"
#include "GameFramework/GameStateBase.h"
#include "GameFramework/HUD.h"
#include "GameFramework/Pawn.h"
#include "GameFramework/PlayerController.h"
#include "GameFramework/PlayerState.h"
#include "Rendering/DrawElements.h"
#include "Styling/CoreStyle.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/SCompoundWidget.h"
#include "Widgets/SLeafWidget.h"
#include "Widgets/SOverlay.h"

using namespace Atlas;

// Named, not anonymous, and with no using-directive at file scope: unity builds put this file next to others
// with helpers of the same names.
namespace AtlasMinimapDetail
{
	constexpr float SidePixels[] = { 200.f, 270.f, 350.f };    // Small, medium, large
	constexpr float PixelsPerMetre[] = { 2.f, 1.f, 0.45f };    // Near, middle, far
	constexpr float EdgeMargin = 24.f;
	// Above the game's compass at the top and its hotbar and health at the bottom.
	constexpr float TopMargin = 64.f;
	constexpr float BottomMargin = 150.f;
	// Waits this long after the player appears before the first paint, which starts the first scan, so that
	// begins after loading has settled.
	constexpr double StartDelaySeconds = 3.0;
	// Under every UMG widget, which AddToViewport puts at 10 and up, so the game's HUD and menus cover it.
	constexpr int32 ViewportZOrder = 5;
	constexpr double LogSeconds = 30.0;
	// With floors above hidden, what is drawn reaches this far above the player's middle, about a metre above the
	// feet. Heights are of each building's middle, so this keeps machines up to about 12 m tall on the player's own
	// floor and drops a floor of foundations overhead from about 6 m up.
	constexpr float CutAboveMetres = 5.f;

	const FLinearColor Background(0.012f, 0.014f, 0.017f, 0.88f);
	const FLinearColor FrameColor(0.02f, 0.02f, 0.025f, 0.95f);
	const FLinearColor Orange(1.f, 0.45f, 0.08f, 1.f);
	const FLinearColor LabelColor(0.85f, 0.87f, 0.9f, 0.95f);
	const FLinearColor OtherPlayerColor(0.25f, 0.8f, 1.f, 1.f);
	// An other player past the edge is pinned this far inside it, drawn smaller and fainter.
	constexpr float OtherEdgeInset = 7.f;

	/** Another player, for the overlay: where they are from the local player, in minimap units, and their name. */
	struct FOtherPlayer
	{
		FVector2f Offset;
		float FacingRadians = 0.f;
		FString Name;
	};

	FVector2f ToUv(const FVector& Location)
	{
		return FVector2f(float((Location.X - MapWestCm) / MapWidthCm), float((Location.Y - MapNorthCm) / MapHeightCm));
	}

	float SideOf(const FSettings& Settings)
	{
		return SidePixels[FMath::Clamp(Settings.MinimapSize, 0, 2)];
	}

	float LocalPerMetreOf(const FSettings& Settings)
	{
		return PixelsPerMetre[FMath::Clamp(Settings.MinimapZoom, 0, 2)];
	}

	/** A round length for the scale bar, close to Wanted metres. */
	int32 NiceMetres(float Wanted)
	{
		static const int32 Steps[] = { 10, 20, 25, 50, 100, 200, 250, 500, 1000, 2000 };
		int32 Best = Steps[0];
		for (const int32 Step : Steps)
		{
			if (Step <= Wanted)
			{
				Best = Step;
			}
		}
		return Best;
	}

	/** The map part: terrain and the Atlas layer around Centre. */
	class SAtlasMinimapMap : public SLeafWidget
	{
	public:
		SLATE_BEGIN_ARGS(SAtlasMinimapMap) {}
		SLATE_END_ARGS()

		void Construct(const FArguments&)
		{
			Painter.SetMinimal(true);
		}

		virtual FVector2D ComputeDesiredSize(float) const override { return FVector2D::ZeroVector; }

		void SetView(FVector2f InCentre, float InLocalPerMetre, float InMaxHeightMetres)
		{
			Centre = InCentre;
			LocalPerMetre = InLocalPerMetre;
			Painter.SetMaxHeight(InMaxHeightMetres);
		}

		void ResetPainter()
		{
			Painter.Reset();
		}

		// Timings for the log, taken and cleared by the minimap.
		double PaintSeconds = 0.0;
		double PeakSeconds = 0.0;
		int32 Paints = 0;
		int64 PeakQuads = 0;

		virtual int32 OnPaint(const FPaintArgs& Args, const FGeometry& AllottedGeometry, const FSlateRect& MyCullingRect,
			FSlateWindowElementList& OutDrawElements, int32 LayerId, const FWidgetStyle& InWidgetStyle, bool bParentEnabled) const override
		{
			return const_cast<SAtlasMinimapMap*>(this)->Paint(AllottedGeometry, MyCullingRect, OutDrawElements, LayerId);
		}

	private:
		FAtlasMapPainter Painter;
		FVector2f Centre = FVector2f(0.5f);
		float LocalPerMetre = 1.f;

		int32 Paint(const FGeometry& Geometry, const FSlateRect& CullingRect, FSlateWindowElementList& OutDrawElements, int32 LayerId)
		{
			static const FSlateColorBrush Solid(FLinearColor::White);
			const double Start = FPlatformTime::Seconds();

			int32 Layer = LayerId;
			FSlateDrawElement::MakeBox(OutDrawElements, Layer, Geometry.ToPaintGeometry(), &Solid, ESlateDrawEffect::None, Background);

			UAtlasSubsystem* Atlas = UAtlasSubsystem::GetActive();
			if (!Atlas)
			{
				return Layer;
			}

			const FVector2f Size(Geometry.GetLocalSize());
			const float Zoom = LocalPerMetre * MapWidthMetres; // Local units one whole map width spans
			const FVector2f LocalOrigin = Size * 0.5f - Centre * Zoom;
			const FVector2f Origin(Geometry.LocalToAbsolute(FVector2D(LocalOrigin)));
			const float ScaleX = Zoom * Geometry.Scale;
			const FVector2f Scale(ScaleX, ScaleX);

			// The painter and the terrain draw the whole map; this keeps them to the square.
			const FVector2f AbsMin(Geometry.LocalToAbsolute(FVector2D::ZeroVector));
			const FVector2f AbsMax(Geometry.LocalToAbsolute(FVector2D(Size)));
			const FSlateRect AbsBox(AbsMin.X, AbsMin.Y, AbsMax.X, AbsMax.Y);
			const FSlateRect MapCulling = AbsBox.IntersectionWith(CullingRect);
			OutDrawElements.PushClip(FSlateClippingZone(AbsBox));

			Layer++;
			bool bTerrain = false;
			if (Atlas->GetSettings().bRealisticTerrain)
			{
				const int32 Drawn = Realistic::Paint(Origin, Scale, MapCulling, OutDrawElements, Layer);
				if (Drawn != INDEX_NONE)
				{
					Layer = Drawn;
					bTerrain = true;
				}
			}
			if (!bTerrain)
			{
				if (const FSlateBrush* Terrain = MapWindow::GetTerrainBrush())
				{
					FSlateDrawElement::MakeBox(OutDrawElements, Layer, FPaintGeometry(Origin, Scale, 1.f), Terrain);
				}
			}

			int64 Quads = 0;
			if (FAtlasMapPainter::HasAnythingToDraw(*Atlas))
			{
				Layer = Painter.Paint(*Atlas, EView::Game, Origin, Scale, MapCulling, OutDrawElements, Layer, false, TEXT("Minimap paint"));
				Quads = Painter.GetLastDrawnInstances();
			}
			OutDrawElements.PopClip();

			const double Seconds = FPlatformTime::Seconds() - Start;
			PaintSeconds += Seconds;
			PeakSeconds = FMath::Max(PeakSeconds, Seconds);
			PeakQuads = FMath::Max(PeakQuads, Quads);
			Paints++;
			return Layer;
		}
	};

	/** Drawn over the map part every frame: the player, north, the scale bar and the frame. */
	class SAtlasMinimapOverlay : public SLeafWidget
	{
	public:
		SLATE_BEGIN_ARGS(SAtlasMinimapOverlay) {}
		SLATE_END_ARGS()

		void Construct(const FArguments&)
		{
			ForceVolatile(true);
		}

		virtual FVector2D ComputeDesiredSize(float) const override { return FVector2D::ZeroVector; }

		void SetView(float InFacingRadians, float InLocalPerMetre)
		{
			FacingRadians = InFacingRadians;
			LocalPerMetre = InLocalPerMetre;
		}

		TArray<FOtherPlayer>& EditOthers() { return Others; }

		virtual int32 OnPaint(const FPaintArgs& Args, const FGeometry& Geometry, const FSlateRect& MyCullingRect,
			FSlateWindowElementList& OutDrawElements, int32 LayerId, const FWidgetStyle& InWidgetStyle, bool bParentEnabled) const override
		{
			static const FSlateRoundedBoxBrush Dot(FLinearColor::White, 5.f, FLinearColor(0.02f, 0.02f, 0.02f, 1.f), 1.5f);
			static const FSlateFontInfo Font = FCoreStyle::GetDefaultFontStyle("Bold", 9);

			const FVector2f Size(Geometry.GetLocalSize());
			const FVector2f Middle = Size * 0.5f;
			int32 Layer = LayerId;

			// Other players, under the local one. One past the edge is pinned to it, smaller, fainter and unnamed,
			// so it still says which way they are.
			if (Others.Num() > 0)
			{
				static const FSlateFontInfo NameFont = FCoreStyle::GetDefaultFontStyle("Bold", 8);
				const TSharedRef<FSlateFontMeasure> NameMeasure = FSlateApplication::Get().GetRenderer()->GetFontMeasureService();
				const int32 Base = Layer;
				for (const FOtherPlayer& Other : Others)
				{
					const FVector2f Wanted = Middle + Other.Offset;
					const FVector2f Pinned(FMath::Clamp(Wanted.X, OtherEdgeInset, Size.X - OtherEdgeInset),
						FMath::Clamp(Wanted.Y, OtherEdgeInset, Size.Y - OtherEdgeInset));
					const bool bInside = Pinned.Equals(Wanted, 0.01f);
					const float Radius = bInside ? 4.5f : 3.5f;
					const FLinearColor Color = bInside ? OtherPlayerColor : OtherPlayerColor.CopyWithNewOpacity(0.7f);
					if (bInside)
					{
						const FVector2f Facing(FMath::Cos(Other.FacingRadians), FMath::Sin(Other.FacingRadians));
						const TArray<FVector2f> FacingLine = { Pinned, Pinned + Facing * 12.f };
						FSlateDrawElement::MakeLines(OutDrawElements, Base + 1, Geometry.ToPaintGeometry(), FacingLine, ESlateDrawEffect::None, Color, true, 2.f);
					}
					FSlateDrawElement::MakeBox(OutDrawElements, Base + 2,
						Geometry.ToPaintGeometry(FVector2f(Radius * 2.f), FSlateLayoutTransform(Pinned - FVector2f(Radius))), &Dot, ESlateDrawEffect::None, Color);
					if (bInside && !Other.Name.IsEmpty())
					{
						const FVector2f NameSize(NameMeasure->Measure(Other.Name, NameFont));
						const float NameX = FMath::Clamp(Pinned.X - NameSize.X * 0.5f, 2.f, FMath::Max(2.f, Size.X - NameSize.X - 2.f));
						const float NameY = Pinned.Y - Radius - NameSize.Y - 1.f >= 2.f ? Pinned.Y - Radius - NameSize.Y - 1.f : Pinned.Y + Radius + 1.f;
						PaintText(Geometry, OutDrawElements, Base + 3, FVector2f(NameX, NameY), Other.Name, NameFont);
					}
				}
				Layer = Base + 4;
			}

			// The player in the middle: a dot with a short line for where the camera faces.
			const FVector2f Facing(FMath::Cos(FacingRadians), FMath::Sin(FacingRadians));
			const TArray<FVector2f> Line = { Middle, Middle + Facing * 16.f };
			FSlateDrawElement::MakeLines(OutDrawElements, ++Layer, Geometry.ToPaintGeometry(), Line, ESlateDrawEffect::None, Orange, true, 2.5f);
			FSlateDrawElement::MakeBox(OutDrawElements, ++Layer, Geometry.ToPaintGeometry(FVector2f(10.f), FSlateLayoutTransform(Middle - FVector2f(5.f))),
				&Dot, ESlateDrawEffect::None, Orange);

			// North, and a scale bar of a round length about a third of the way across.
			const TSharedRef<FSlateFontMeasure> Measure = FSlateApplication::Get().GetRenderer()->GetFontMeasureService();
			const FVector2f NorthSize(Measure->Measure(TEXT("N"), Font));
			PaintText(Geometry, OutDrawElements, ++Layer, FVector2f(Middle.X - NorthSize.X * 0.5f, 4.f), TEXT("N"), Font);
			Layer++;

			const int32 BarMetres = NiceMetres(Size.X * 0.3f / LocalPerMetre);
			const float BarLength = BarMetres * LocalPerMetre;
			const FVector2f BarStart(10.f, Size.Y - 10.f);
			const TArray<FVector2f> Bar = {
				BarStart - FVector2f(0.f, 5.f), BarStart, BarStart + FVector2f(BarLength, 0.f), BarStart + FVector2f(BarLength, -5.f) };
			FSlateDrawElement::MakeLines(OutDrawElements, ++Layer, Geometry.ToPaintGeometry(), Bar, ESlateDrawEffect::None, FLinearColor(0.f, 0.f, 0.f, 0.8f), true, 3.5f);
			FSlateDrawElement::MakeLines(OutDrawElements, ++Layer, Geometry.ToPaintGeometry(), Bar, ESlateDrawEffect::None, LabelColor, true, 1.5f);
			const FString BarText = BarMetres >= 1000 ? FString::Printf(TEXT("%d km"), BarMetres / 1000) : FString::Printf(TEXT("%d m"), BarMetres);
			const FVector2f BarTextSize(Measure->Measure(BarText, Font));
			PaintText(Geometry, OutDrawElements, ++Layer, FVector2f(BarStart.X + BarLength + 5.f, BarStart.Y - BarTextSize.Y * 0.5f - 2.f), BarText, Font);
			Layer++;

			// The frame as lines: MakeBox fills a rounded box brush with the colour it is given, not the brush's own,
			// so a box brush for an outline also lays its colour over everything inside it.
			const TArray<FVector2f> Frame = { FVector2f(1.f), FVector2f(Size.X - 1.f, 1.f), Size - FVector2f(1.f), FVector2f(1.f, Size.Y - 1.f), FVector2f(1.f) };
			FSlateDrawElement::MakeLines(OutDrawElements, ++Layer, Geometry.ToPaintGeometry(), Frame, ESlateDrawEffect::None, FrameColor, true, 2.f);
			return Layer;
		}

	private:
		float FacingRadians = 0.f;
		float LocalPerMetre = 1.f;
		TArray<FOtherPlayer> Others;

		static void PaintText(const FGeometry& Geometry, FSlateWindowElementList& Out, int32 LayerId, FVector2f Where, const FString& Text,
			const FSlateFontInfo& Font)
		{
			// A dark copy a pixel down and right keeps it readable over bright terrain.
			const FPaintGeometry Shadow = Geometry.ToPaintGeometry(FVector2f(200.f, 20.f), FSlateLayoutTransform(Where + FVector2f(1.f)));
			FSlateDrawElement::MakeText(Out, LayerId, Shadow, Text, Font, ESlateDrawEffect::None, FLinearColor(0.f, 0.f, 0.f, 0.8f));
			FSlateDrawElement::MakeText(Out, LayerId + 1, Geometry.ToPaintGeometry(FVector2f(200.f, 20.f), FSlateLayoutTransform(Where)),
				Text, Font, ESlateDrawEffect::None, LabelColor);
		}
	};

	/** Fills the viewport, places the square in its corner, decides when it shows and when the map part redraws. */
	class SAtlasMinimap : public SCompoundWidget
	{
	public:
		SLATE_BEGIN_ARGS(SAtlasMinimap) {}
		SLATE_END_ARGS()

		void Construct(const FArguments&)
		{
			SetVisibility(EVisibility::HitTestInvisible);
			Map = SNew(SAtlasMinimapMap);
			Overlay = SNew(SAtlasMinimapOverlay);

			ChildSlot
			[
				SNew(SOverlay)
				+ SOverlay::Slot()
				.Expose(CornerSlot)
				.HAlign(HAlign_Right)
				.VAlign(VAlign_Top)
				[
					SNew(SBox)
					.Visibility_Lambda([this]() { return bShown ? EVisibility::HitTestInvisible : EVisibility::Collapsed; })
					.WidthOverride_Lambda([this]() { return Side; })
					.HeightOverride_Lambda([this]() { return Side; })
					[
						SNew(SOverlay)
						+ SOverlay::Slot()[Map.ToSharedRef()]
						+ SOverlay::Slot()[Overlay.ToSharedRef()]
					]
				]
			];
			ApplyCorner(1);
		}

		virtual ~SAtlasMinimap() override = default;

		virtual void Tick(const FGeometry& AllottedGeometry, const double InCurrentTime, const float InDeltaTime) override
		{
			const double Start = FPlatformTime::Seconds();
			Update();
			TickSeconds += FPlatformTime::Seconds() - Start;
			Ticks++;
			if (Start - LastLogSeconds >= LogSeconds)
			{
				Log(Start - LastLogSeconds);
				LastLogSeconds = Start;
			}
		}

	private:
		TSharedPtr<SAtlasMinimapMap> Map;
		TSharedPtr<SAtlasMinimapOverlay> Overlay;
		SOverlay::FOverlaySlot* CornerSlot = nullptr;

		bool bShown = false;
		bool bPainterInUse = false;
		float Side = 270.f;
		int32 AppliedCorner = -1;
		double PawnSeenSeconds = 0.0;

		double TickSeconds = 0.0;
		int32 Ticks = 0;
		int32 ShownTicks = 0;
		double LastLogSeconds = FPlatformTime::Seconds();

		void ApplyCorner(int32 Corner)
		{
			if (!CornerSlot || Corner == AppliedCorner)
			{
				return;
			}
			AppliedCorner = Corner;
			const bool bRight = Corner == 1 || Corner == 3;
			const bool bBottom = Corner >= 2;
			CornerSlot->SetHorizontalAlignment(bRight ? HAlign_Right : HAlign_Left);
			CornerSlot->SetVerticalAlignment(bBottom ? VAlign_Bottom : VAlign_Top);
			CornerSlot->SetPadding(FMargin(EdgeMargin, bBottom ? 0.f : TopMargin, EdgeMargin, bBottom ? BottomMargin : 0.f));
		}

		/** The pawn to centre on, or null when the minimap should not show at all. */
		APawn* ShownPawn(UAtlasSubsystem& Atlas)
		{
			UWorld* World = Atlas.GetWorld();
			APlayerController* Controller = World ? World->GetFirstPlayerController() : nullptr;
			APawn* Pawn = Controller ? Controller->GetPawn() : nullptr;
			if (!Pawn)
			{
				PawnSeenSeconds = 0.0;
				return nullptr;
			}
			const double Now = FPlatformTime::Seconds();
			if (PawnSeenSeconds == 0.0)
			{
				PawnSeenSeconds = Now;
			}
			const AHUD* Hud = Controller->GetHUD();
			if (Now - PawnSeenSeconds < StartDelaySeconds || !Atlas.GetSettings().bMinimap || Atlas.IsGameMapShown()
				|| Controller->ShouldShowMouseCursor() || (Hud && !Hud->bShowHUD))
			{
				return nullptr;
			}
			return Pawn;
		}

		void Update()
		{
			UAtlasSubsystem* Atlas = UAtlasSubsystem::GetActive();
			APawn* Pawn = Atlas ? ShownPawn(*Atlas) : nullptr;
			bShown = Pawn != nullptr;
			if (!Pawn)
			{
				// Turned off: its copy of the buildings goes, and comes back from the grid when it is turned on again.
				if (bPainterInUse && (!Atlas || !Atlas->GetSettings().bMinimap))
				{
					Map->ResetPainter();
					bPainterInUse = false;
				}
				return;
			}
			ShownTicks++;
			bPainterInUse = true;

			// Every frame, drawn or not: the first scan runs a slice a frame, and building changes are applied.
			Atlas->EnsureScanned();
			Atlas->Pump(false);

			const FSettings& Settings = Atlas->GetSettings();
			ApplyCorner(FMath::Clamp(Settings.MinimapCorner, 0, 3));
			Side = SideOf(Settings);
			const float LocalPerMetre = LocalPerMetreOf(Settings);

			const AController* Controller = Pawn->GetController();
			const float Yaw = MapAngle(FMath::DegreesToRadians(Controller ? Controller->GetControlRotation().Yaw : Pawn->GetActorRotation().Yaw));
			Overlay->SetView(Yaw, LocalPerMetre);

			// Whole metres, so walking up a ramp changes it now and then, not every frame.
			const FVector Location = Pawn->GetActorLocation();
			const float MaxHeight = Settings.bMinimapCutAbove ? FMath::RoundToFloat(float(Location.Z / 100.0) + CutAboveMetres) : TNumericLimits<float>::Max();
			Map->SetView(ToUv(Location), LocalPerMetre, MaxHeight);

			GatherOthers(*Pawn, Location, LocalPerMetre);
		}

		/**
		 * Every other player whose pawn this machine has. World X is east and Y south, the same as the minimap's
		 * axes, so the offset is the world difference scaled. A client only has the pawns the server replicates to
		 * it, so a player far enough away to be out of network range is not shown.
		 */
		void GatherOthers(const APawn& LocalPawn, const FVector& Location, float LocalPerMetre)
		{
			TArray<FOtherPlayer>& Others = Overlay->EditOthers();
			Others.Reset();
			const UWorld* World = LocalPawn.GetWorld();
			const AGameStateBase* GameState = World ? World->GetGameState() : nullptr;
			if (!GameState)
			{
				return;
			}
			const APlayerState* LocalState = LocalPawn.GetPlayerState();
			for (const APlayerState* State : GameState->PlayerArray)
			{
				if (!State || State == LocalState || State->IsInactive())
				{
					continue;
				}
				const APawn* OtherPawn = State->GetPawn();
				if (!OtherPawn || OtherPawn == &LocalPawn)
				{
					continue;
				}
				const FVector Delta = OtherPawn->GetActorLocation() - Location;
				FOtherPlayer& Other = Others.AddDefaulted_GetRef();
				Other.Offset = FVector2f(float(Delta.X), float(Delta.Y)) * (LocalPerMetre / 100.f);
				const AController* OtherController = OtherPawn->GetController();
				// Remote players' controllers live on the server only; their pawn's rotation is what replicates.
				Other.FacingRadians = MapAngle(FMath::DegreesToRadians(OtherController ? OtherController->GetControlRotation().Yaw : OtherPawn->GetActorRotation().Yaw));
				Other.Name = State->GetPlayerName();
			}
		}

		void Log(double Seconds)
		{
			if (Map->Paints > 0 || ShownTicks > 0)
			{
				UE_LOG(LogFactoryAtlas, Display,
					TEXT("Minimap: shown %d of %d frames, %.1f us a frame to update; map drawn %d times in %.0f s, %.0f us each, at most %.0f us and %lld quads"),
					ShownTicks, Ticks, Ticks > 0 ? TickSeconds / Ticks * 1e6 : 0.0, Map->Paints, Seconds,
					Map->Paints > 0 ? Map->PaintSeconds / Map->Paints * 1e6 : 0.0, Map->PeakSeconds * 1e6, Map->PeakQuads);
			}
			Map->PaintSeconds = 0.0;
			Map->PeakSeconds = 0.0;
			Map->Paints = 0;
			Map->PeakQuads = 0;
			TickSeconds = 0.0;
			Ticks = 0;
			ShownTicks = 0;
		}
	};

	TSharedPtr<SWidget> Widget;
	TWeakObjectPtr<UGameViewportClient> Viewport;
}

namespace Atlas::Minimap
{
	using namespace AtlasMinimapDetail; // Only in here: at file scope a unity build would share it with other files

	void Attach(UWorld& World)
	{
		if (IsRunningDedicatedServer() || !FSlateApplication::IsInitialized() || !World.IsGameWorld())
		{
			return;
		}
		UGameViewportClient* GameViewport = World.GetGameViewport();
		if (!GameViewport || (Widget.IsValid() && Viewport.Get() == GameViewport))
		{
			return;
		}
		Detach();
		Widget = SNew(SAtlasMinimap);
		Viewport = GameViewport;
		GameViewport->AddViewportWidgetContent(Widget.ToSharedRef(), ViewportZOrder);
		UE_LOG(LogFactoryAtlas, Display, TEXT("Minimap added to the game viewport"));
	}

	void Detach()
	{
		if (!Widget.IsValid())
		{
			return;
		}
		if (UGameViewportClient* GameViewport = Viewport.Get())
		{
			GameViewport->RemoveViewportWidgetContent(Widget.ToSharedRef());
		}
		Widget.Reset();
		Viewport.Reset();
	}
}
