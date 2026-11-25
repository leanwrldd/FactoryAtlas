#include "AtlasMapLayer.h"

#include "AtlasMapWindow.h"
#include "AtlasRealistic.h"
#include "AtlasSubsystem.h"
#include "Blueprint/WidgetTree.h"
#include "Components/Image.h"
#include "FactoryAtlas.h"
#include "Framework/Application/SlateApplication.h"
#include "Widgets/SOverlay.h"

using namespace Atlas;

namespace AtlasLayerDetail
{
	constexpr double HoverIntervalSeconds = 0.08;
}

UAtlasMapLayer::UAtlasMapLayer(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	SetVisibilityInternal(ESlateVisibility::HitTestInvisible);
}

void UAtlasMapLayer::NativeConstruct()
{
	Super::NativeConstruct();
	UE_LOG(LogFactoryAtlas, Display, TEXT("[frame %llu] Map layer constructed"), GFrameCounter);
	if (UAtlasSubsystem* Atlas = UAtlasSubsystem::GetActive())
	{
		Atlas->OnMapOpened();
		Atlas->OnGameMapShown();
		Atlas->MinimizePanelForBasic();
	}

	// The hook places this layer inside Widget_Map, which sits inside Widget_MapContainer. Both hold mMaxZoom.
	ZoomOwners.Reset();
	for (UObject* Outer = GetOuter(); Outer; Outer = Outer->GetOuter())
	{
		if (UUserWidget* Widget = Cast<UUserWidget>(Outer))
		{
			ZoomOwners.Add(Widget);
		}
	}
	AppliedZoomFactor = 0;

	// Road Maker adds its layer whenever it notices the map, so look for a few seconds.
	FTSTicker::GetCoreTicker().RemoveTicker(RoadMakerTicker);
	RoadMakerTicker = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateWeakLambda(this, [this, Tries = 0](float) mutable
	{
		return !RaiseRoadMakerLayer() && ++Tries < 40;
	}), 0.25f);

	// The game's map image, lent to the separate map window, which has no map of its own to draw on.
	// Its brush changes after construction, so it is read again while painting.
	MapImage.Reset();
	if (ZoomOwners.Num() > 0 && ZoomOwners[0].IsValid() && ZoomOwners[0]->WidgetTree)
	{
		UWidget* Found = ZoomOwners[0]->WidgetTree->FindWidget(TEXT("mMap"));
		MapImage = Cast<UImage>(Found);
		if (!MapImage.IsValid())
		{
			UE_LOG(LogFactoryAtlas, Display, TEXT("Map image not found for the map window (mMap is %s)"), Found ? *Found->GetClass()->GetName() : TEXT("missing"));
		}
	}
}

void UAtlasMapLayer::NativeDestruct()
{
	UE_LOG(LogFactoryAtlas, Display, TEXT("[frame %llu] Map layer destructed"), GFrameCounter);
	FTSTicker::GetCoreTicker().RemoveTicker(RoadMakerTicker);
	RoadMakerTicker.Reset();
	Painter.Reset();
	if (UAtlasSubsystem* Atlas = UAtlasSubsystem::GetActive())
	{
		Atlas->ClearHover(EView::Game);
		Atlas->SetPointerOverPanel(false, EView::Game);
		Atlas->OnMapClosed(EView::Game);
		Atlas->OnGameMapHidden();
	}
	Super::NativeDestruct();
}

void UAtlasMapLayer::ApplyZoomLimit(int32 Factor)
{
	if (Factor == AppliedZoomFactor)
	{
		return;
	}
	AppliedZoomFactor = Factor;

	for (const TWeakObjectPtr<UUserWidget>& Owner : ZoomOwners)
	{
		UUserWidget* Widget = Owner.Get();
		FNumericProperty* Property = Widget ? CastField<FNumericProperty>(Widget->GetClass()->FindPropertyByName(TEXT("mMaxZoom"))) : nullptr;
		if (!Property || !Property->IsFloatingPoint())
		{
			continue;
		}
		const double Base = Property->GetFloatingPointPropertyValue(Property->ContainerPtrToValuePtr<void>(Widget->GetClass()->GetDefaultObject()));
		Property->SetFloatingPointPropertyValue(Property->ContainerPtrToValuePtr<void>(Widget), Base * Factor);
		UE_LOG(LogFactoryAtlas, Display, TEXT("Zoom limit on %s: %.0f (game default %.0f)"), *Widget->GetClass()->GetName(), Base * Factor, Base);
	}
}

namespace AtlasLayerDetail
{
	bool HoldsWidgetOfType(const TSharedRef<SWidget>& Widget, const FName Type, int32 Depth)
	{
		if (Widget->GetType() == Type)
		{
			return true;
		}
		FChildren* Children = Depth > 0 ? Widget->GetChildren() : nullptr;
		for (int32 i = 0; Children && i < Children->Num(); i++)
		{
			if (HoldsWidgetOfType(Children->GetChildAt(i), Type, Depth - 1))
			{
				return true;
			}
		}
		return false;
	}
}

bool UAtlasMapLayer::RaiseRoadMakerLayer()
{
	static const FName OverlayType(TEXT("SOverlay"));
	static const FName RoadsType(TEXT("SRMMapRoadsLayer"));

	// Our own widget, and the overlay slot that holds it.
	TSharedPtr<SWidget> Mine = GetCachedWidget();
	TSharedPtr<SWidget> Parent = Mine ? Mine->GetParentWidget() : nullptr;
	for (int32 Depth = 0; Parent && Parent->GetType() != OverlayType && Depth < 4; Depth++)
	{
		Mine = Parent;
		Parent = Parent->GetParentWidget();
	}
	if (!Parent || Parent->GetType() != OverlayType)
	{
		return false;
	}
	SOverlay& Overlay = static_cast<SOverlay&>(*Parent);
	FChildren* Children = Overlay.GetChildren();

	int32 MineIndex = INDEX_NONE;
	int32 RoadsIndex = INDEX_NONE;
	for (int32 i = 0; i < Children->Num(); i++)
	{
		const TSharedRef<SWidget> Child = Children->GetChildAt(i);
		if (Child == Mine)
		{
			MineIndex = i;
		}
		else if (RoadsIndex == INDEX_NONE && AtlasLayerDetail::HoldsWidgetOfType(Child, RoadsType, 4))
		{
			RoadsIndex = i;
		}
	}
	if (MineIndex == INDEX_NONE || RoadsIndex == INDEX_NONE)
	{
		return false; // Road Maker not installed, or its layer not added yet
	}
	if (RoadsIndex > MineIndex)
	{
		UE_LOG(LogFactoryAtlas, Display, TEXT("Road Maker's map layer is already above Atlas (slot %d, ours %d)"), RoadsIndex, MineIndex);
		return true;
	}

	const SOverlay::FOverlaySlot& MineSlot = static_cast<const SOverlay::FOverlaySlot&>(Children->GetSlotAt(MineIndex));
	const SOverlay::FOverlaySlot& RoadsSlot = static_cast<const SOverlay::FOverlaySlot&>(Children->GetSlotAt(RoadsIndex));
	const int32 ZOrder = MineSlot.GetZOrder();
	const FMargin RoadsPadding = RoadsSlot.GetPadding();
	const EHorizontalAlignment HAlign = RoadsSlot.GetHorizontalAlignment();
	const EVerticalAlignment VAlign = RoadsSlot.GetVerticalAlignment();
	const TSharedRef<SWidget> Roads = Children->GetChildAt(RoadsIndex);

	// Re-added at our Z order, it lands after us and before the next slot up, the game's icons.
	Overlay.RemoveSlot(Roads);
	Overlay.AddSlot(ZOrder).HAlign(HAlign).VAlign(VAlign).Padding(RoadsPadding)[Roads];
	UE_LOG(LogFactoryAtlas, Display, TEXT("Moved Road Maker's map layer from slot %d to above Atlas (Z order %d)"), RoadsIndex, ZOrder);
	return true;
}

void UAtlasMapLayer::UpdateHover(UAtlasSubsystem& Atlas, const FGeometry& Geometry, float PixelsPerMetre)
{
	const FSettings& Settings = Atlas.GetSettings();
	// Wire mode finds the building to connect through the hover, so it needs it even with the label and highlight off.
	if (!Settings.bHoverLabel && !Settings.bHighlight && !Atlas.IsWiring(EView::Game) && !Atlas.IsPlacing(EView::Game))
	{
		Atlas.ClearHover(EView::Game);
		return;
	}

	const double Now = FPlatformTime::Seconds();
	const FVector2f Pointer(FSlateApplication::Get().GetCursorPos());
	const double Interval = Atlas.WantsHoverEveryFrame() ? 0.0 : AtlasLayerDetail::HoverIntervalSeconds;
	if (Now - LastHoverSeconds < Interval || Pointer.Equals(LastCursor, 0.5f))
	{
		return;
	}
	LastHoverSeconds = Now;
	LastCursor = Pointer;

	// The game's own menus sit on top of the map; hovering through them would label buildings beneath.
	// The pointer may also be over the separate map window, which keeps its own hover.
	if (Atlas.IsPointOnMap(Pointer, EView::Game))
	{
		const FVector2f Size(Geometry.GetLocalSize());
		const FVector2f Local(Geometry.AbsoluteToLocal(Pointer));
		Atlas.UpdateHover(Local / Size, PixelsPerMetre, EView::Game);
	}
	else
	{
		Atlas.ClearHover(EView::Game);
	}
}

int32 UAtlasMapLayer::NativePaint(const FPaintArgs& Args, const FGeometry& AllottedGeometry, const FSlateRect& MyCullingRect,
	FSlateWindowElementList& OutDrawElements, int32 LayerId, const FWidgetStyle& InWidgetStyle, bool bParentEnabled) const
{
	const int32 SuperLayer = Super::NativePaint(Args, AllottedGeometry, MyCullingRect, OutDrawElements, LayerId, InWidgetStyle, bParentEnabled);

	UAtlasSubsystem* Atlas = UAtlasSubsystem::GetActive();
	UAtlasMapLayer* Self = const_cast<UAtlasMapLayer*>(this);
	if (!Atlas)
	{
		return SuperLayer;
	}

	// The first paint is the first moment the map is really on screen, so a map that is never
	// opened costs nothing. Scanning is kept alive even while the layer is hidden, for the menu.
	Atlas->EnsureScanned();
	Atlas->Pump();
	Self->ApplyZoomLimit(Atlas->GetSettings().ZoomFactor);
	if (const UImage* Image = MapImage.Get())
	{
		MapWindow::SetTerrainBrush(Image->GetBrush()); // Returns at once when nothing changed
	}
	if (ZoomOwners.Num() > 0 && ZoomOwners[0].IsValid())
	{
		Atlas->SetMapWidget(ZoomOwners[0]->GetCachedWidget(), EView::Game);
	}

	const FVector2f Size(AllottedGeometry.GetLocalSize());
	const FSlateRenderTransform& Transform = AllottedGeometry.GetAccumulatedRenderTransform();
	const FVector2f Origin = Transform.TransformPoint(FVector2f::ZeroVector);
	const FVector2f AxisX = Transform.TransformPoint(FVector2f(Size.X, 0.f)) - Origin;
	const FVector2f AxisY = Transform.TransformPoint(FVector2f(0.f, Size.Y)) - Origin;
	const FVector2f Scale(AxisX.X, AxisY.Y);
	const float PixelsPerMetre = FMath::Abs(Scale.X) / MapWidthMetres;
	// For the HUD, which draws the measure tool over this map. Same space as the selection anchor below.
	Atlas->SetMapTransform(EView::Game, Origin, Scale);

	// The realistic imagery covers the game's map image, which sits just beneath this layer and shows through
	// until the first tiles are ready. The game's own map icons stay on top of both.
	int32 Layer = SuperLayer;
	if (Atlas->GetSettings().bRealisticTerrain)
	{
		const int32 Drawn = Realistic::Paint(Origin, Scale, MyCullingRect, OutDrawElements, Layer + 1);
		if (Drawn != INDEX_NONE)
		{
			Layer = Drawn;
		}
	}

	// The configure panel follows the selected building as the map pans and zooms.
	if (Atlas->HasSelection())
	{
		const FDecoded Record(Atlas->GetSelectionRecord());
		const FVector2f Uv(float(Record.X) / PositionMax, float(Record.Y) / PositionMax);
		const float ReachMetres = FVector2f(float(Record.HalfX), float(Record.HalfY)).Size() / 10.f;
		Atlas->SetSelectionAnchor(Origin + Scale * Uv, ReachMetres * PixelsPerMetre, EView::Game);
	}

	// For finding the port under the cursor. Paint space is the game window's, which starts at the desktop's corner.
	const FVector2f CursorLocal(AllottedGeometry.AbsoluteToLocal(FSlateApplication::Get().GetCursorPos()));
	Atlas->SetMapCursor(EView::Game, CursorLocal / Size, PixelsPerMetre);

	if (!FAtlasMapPainter::HasAnythingToDraw(*Atlas))
	{
		return Layer;
	}
	Self->UpdateHover(*Atlas, AllottedGeometry, PixelsPerMetre);
	return Self->Painter.Paint(*Atlas, EView::Game, Origin, Scale, MyCullingRect, OutDrawElements, Layer, Atlas->GetHoverView() == EView::Game, TEXT("Paint"));
}
