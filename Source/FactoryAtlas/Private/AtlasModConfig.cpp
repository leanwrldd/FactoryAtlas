#include "AtlasModConfig.h"

#include "AtlasSubsystem.h"
#include "Configuration/ConfigManager.h"
#include "Configuration/Properties/ConfigPropertyBool.h"
#include "Configuration/Properties/ConfigPropertySection.h"
#include "Configuration/Properties/WidgetExtension/CP_Bool.h"
#include "Configuration/Properties/WidgetExtension/CP_Section.h"
#include "Engine/GameInstance.h"
#include "Engine/World.h"
#include "FactoryAtlas.h"

namespace
{
	const TCHAR* const ModReference = TEXT("FactoryAtlas");

	// The bare native UConfigProperty classes save fine but draw no widget in the mod settings menu;
	// the widget logic only exists on SML's Blueprint subclasses.
	UClass* LoadPropertyClass(const TCHAR* Path, UClass* Fallback)
	{
		UClass* Loaded = StaticLoadClass(UConfigProperty::StaticClass(), nullptr, Path);
		if (!Loaded)
		{
			UE_LOG(LogFactoryAtlas, Error, TEXT("Could not load %s; the mod settings menu will show no widget for it"), Path);
			return Fallback;
		}
		return Loaded;
	}

	UClass* SectionClass()
	{
		static UClass* Cached = LoadPropertyClass(
			TEXT("/SML/Interface/UI/Menu/Mods/ConfigProperties/BP_ConfigPropertySection.BP_ConfigPropertySection_C"),
			UConfigPropertySection::StaticClass());
		return Cached;
	}

	UClass* BoolClass()
	{
		static UClass* Cached = LoadPropertyClass(
			TEXT("/SML/Interface/UI/Menu/Mods/ConfigProperties/BP_ConfigPropertyBool.BP_ConfigPropertyBool_C"),
			UConfigPropertyBool::StaticClass());
		return Cached;
	}

	UCP_Section* AddSection(UConfigPropertySection* Parent, FName Name, const TCHAR* Header)
	{
		UCP_Section* Section = NewObject<UCP_Section>(Parent, SectionClass(), Name);
		Section->DisplayName = FText::FromString(Header);
		Section->HasHeader = true;
		Section->HeaderText = FText::FromString(Header);
		Section->WidgetType = ECP_SectionWidgetType::CPS_Vertical;
		Parent->SectionProperties.Add(Name.ToString(), Section);
		return Section;
	}

	void AddBool(UConfigPropertySection* Section, FName Name, const TCHAR* Label, const TCHAR* Tooltip, bool bDefault)
	{
		UCP_Bool* Property = NewObject<UCP_Bool>(Section, BoolClass(), Name);
		Property->DisplayName = FText::FromString(Label);
		Property->Tooltip = FText::FromString(Tooltip);
		Property->DefaultValue = bDefault;
		Property->Value = bDefault;
		// Defaults to true on the Blueprint property classes, which locks editing to the main menu.
		Property->bRequiresWorldReload = false;
		Section->SectionProperties.Add(Name.ToString(), Property);
	}

	void ReadBool(const UConfigPropertySection* Section, const TCHAR* Name, bool& Out)
	{
		if (const UConfigPropertyBool* Property = Cast<UConfigPropertyBool>(Section ? Section->SectionProperties.FindRef(Name) : nullptr))
		{
			Out = Property->Value;
		}
	}
}

UAtlasModConfig::UAtlasModConfig(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	ConfigId.ModReference = ModReference;
	DisplayName = FText::FromString(TEXT("Atlas"));
	Description = FText::FromString(TEXT("What the map shows. Changes apply immediately."));

	UCP_Section* Root = NewObject<UCP_Section>(this, SectionClass(), TEXT("RootSection"));
	Root->WidgetType = ECP_SectionWidgetType::CPS_Vertical;
	RootSection = Root;

	const Atlas::FSettings Defaults;

	// The section keeps its "Basic" key so saved settings carry over.
	UCP_Section* Basic = AddSection(Root, TEXT("Basic"), TEXT("Basic and read-only map"));
	AddBool(Basic, TEXT("Enabled"), TEXT("Basic map"),
		TEXT("Just the buildings. Turns off the hover label and highlight, recipe icons, status lights, ports, collectibles, resources and hazards, and clicking, copying, building and the tools on the map. The Atlas panel opens minimized. Zooming, panning and the panel still work, and your other settings come back when this is off."),
		Defaults.bBasic);
	AddBool(Basic, TEXT("ReadOnly"), TEXT("Read-only map"),
		TEXT("The map only shows: no clicking, copying, building, dismantling or tools, and no ports. The hover label and highlight, recipe icons, status lights, collectibles and resources keep their own settings below. Zooming, panning and the Atlas panel still work."),
		Defaults.bReadOnly);

	UCP_Section* Hover = AddSection(Root, TEXT("Hover"), TEXT("Hover"));
	AddBool(Hover, TEXT("Label"), TEXT("Show building label"),
		TEXT("Shows the name of the building under the cursor."), Defaults.bHoverLabel);
	AddBool(Hover, TEXT("Height"), TEXT("Show height"),
		TEXT("Adds the hovered building's height to its label."), Defaults.bHoverHeight);
	AddBool(Hover, TEXT("Coordinates"), TEXT("Show coordinates"),
		TEXT("Adds the hovered building's coordinates to its label."), Defaults.bHoverCoordinates);
	AddBool(Hover, TEXT("Efficiency"), TEXT("Show efficiency"),
		TEXT("Adds the hovered machine's efficiency, how much of the time it is producing, to its label."), Defaults.bHoverEfficiency);
	AddBool(Hover, TEXT("Clock"), TEXT("Show clock speed"),
		TEXT("Adds the hovered machine's clock speed, and its Somersloop boost if it has one, to its label."), Defaults.bHoverClock);
	AddBool(Hover, TEXT("Highlight"), TEXT("Highlight hovered building"),
		TEXT("Outlines the building under the cursor."), Defaults.bHighlight);

	UCP_Section* Interface = AddSection(Root, TEXT("Interface"), TEXT("Interface"));
	AddBool(Interface, TEXT("Tooltips"), TEXT("Show tooltips"),
		TEXT("Shows a short explanation when the cursor rests on a button or field in the Atlas panel."), Defaults.bTooltips);

	UCP_Section* Map = AddSection(Root, TEXT("Map"), TEXT("Map"));
	AddBool(Map, TEXT("Outlines"), TEXT("Building outlines"),
		TEXT("Draws an outline around every building."), Defaults.bOutlines);
	AddBool(Map, TEXT("RecipeIcons"), TEXT("Recipe icons when zoomed in"),
		TEXT("Shows what each production building makes once the map is zoomed in far enough."), Defaults.bRecipeIcons);
	AddBool(Map, TEXT("Patterns"), TEXT("Foundation patterns"),
		TEXT("Draws the patterns painted on foundations once the map is zoomed in far enough."), Defaults.bPatterns);
	AddBool(Map, TEXT("StatusLights"), TEXT("Status lights when zoomed in"),
		TEXT("A light in each machine's corner once the map is zoomed in far enough: green producing, purple overclocked, yellow standby, red error."),
		Defaults.bStatusLights);
	AddBool(Map, TEXT("HideSpoilers"), TEXT("Hide collectibles, resources and hazards"),
		TEXT("Spoiler-free map: no collectibles, resource nodes, wells, spore flowers, gas pillars or radioactivity."), Defaults.bHideSpoilers);

	UCP_Section* Minimap = AddSection(Root, TEXT("Minimap"), TEXT("Minimap"));
	AddBool(Minimap, TEXT("Enabled"), TEXT("Show minimap"),
		TEXT("A small Atlas map in a corner of the screen while playing, centred on you. Its size, zoom and corner are on the Settings tab of the map's Atlas panel."),
		Defaults.bMinimap);

	UCP_Section* Ports = AddSection(Root, TEXT("Ports"), TEXT("Ports"));
	AddBool(Ports, TEXT("Belt"), TEXT("Belt ports"),
		TEXT("Shows free conveyor ports on machines, belts and lifts. Hidden ports can't be dragged from."), Defaults.bBeltPorts);
	AddBool(Ports, TEXT("Pipe"), TEXT("Pipe ports"),
		TEXT("Shows free pipe ports on machines and pipelines. Hidden ports can't be dragged from."), Defaults.bPipePorts);
	AddBool(Ports, TEXT("Hypertube"), TEXT("Hypertube ports"),
		TEXT("Shows free hypertube ends. Hidden ports can't be dragged from."), Defaults.bHypertubePorts);
	AddBool(Ports, TEXT("Rail"), TEXT("Railway ends"),
		TEXT("Shows free railway track ends. Hidden ends can't be dragged from."), Defaults.bRailPorts);

	UCP_Section* Building = AddSection(Root, TEXT("Building"), TEXT("Building from the map"));
	AddBool(Building, TEXT("AllowClipping"), TEXT("Allow clipping"),
		TEXT("Belts, pipes, hypertubes and tracks dragged between ports on the map may pass through other buildings. Everything else the build gun checks still applies."),
		Defaults.bAllowClipping);
}

bool UAtlasModConfig::Read(const UObject* WorldContext, Atlas::FSettings& Settings)
{
	const UWorld* World = WorldContext ? WorldContext->GetWorld() : nullptr;
	const UGameInstance* GameInstance = World ? World->GetGameInstance() : nullptr;
	const UConfigManager* Manager = GameInstance ? GameInstance->GetSubsystem<UConfigManager>() : nullptr;
	if (!Manager)
	{
		return false;
	}

	FConfigId Id;
	Id.ModReference = ModReference;
	const UConfigPropertySection* Root = Manager->GetConfigurationRootSection(Id);
	if (!Root)
	{
		return false;
	}

	const UConfigPropertySection* Basic = Cast<UConfigPropertySection>(Root->SectionProperties.FindRef(TEXT("Basic")));
	ReadBool(Basic, TEXT("Enabled"), Settings.bBasic);
	ReadBool(Basic, TEXT("ReadOnly"), Settings.bReadOnly);

	const UConfigPropertySection* Hover = Cast<UConfigPropertySection>(Root->SectionProperties.FindRef(TEXT("Hover")));
	ReadBool(Hover, TEXT("Label"), Settings.bHoverLabel);
	ReadBool(Hover, TEXT("Height"), Settings.bHoverHeight);
	ReadBool(Hover, TEXT("Coordinates"), Settings.bHoverCoordinates);
	ReadBool(Hover, TEXT("Efficiency"), Settings.bHoverEfficiency);
	ReadBool(Hover, TEXT("Clock"), Settings.bHoverClock);
	ReadBool(Hover, TEXT("Highlight"), Settings.bHighlight);

	const UConfigPropertySection* Interface = Cast<UConfigPropertySection>(Root->SectionProperties.FindRef(TEXT("Interface")));
	ReadBool(Interface, TEXT("Tooltips"), Settings.bTooltips);

	const UConfigPropertySection* Map = Cast<UConfigPropertySection>(Root->SectionProperties.FindRef(TEXT("Map")));
	ReadBool(Map, TEXT("Outlines"), Settings.bOutlines);
	ReadBool(Map, TEXT("RecipeIcons"), Settings.bRecipeIcons);
	ReadBool(Map, TEXT("Patterns"), Settings.bPatterns);
	ReadBool(Map, TEXT("StatusLights"), Settings.bStatusLights);
	ReadBool(Map, TEXT("HideSpoilers"), Settings.bHideSpoilers);

	const UConfigPropertySection* Minimap = Cast<UConfigPropertySection>(Root->SectionProperties.FindRef(TEXT("Minimap")));
	ReadBool(Minimap, TEXT("Enabled"), Settings.bMinimap);

	const UConfigPropertySection* Ports = Cast<UConfigPropertySection>(Root->SectionProperties.FindRef(TEXT("Ports")));
	ReadBool(Ports, TEXT("Belt"), Settings.bBeltPorts);
	ReadBool(Ports, TEXT("Pipe"), Settings.bPipePorts);
	ReadBool(Ports, TEXT("Hypertube"), Settings.bHypertubePorts);
	ReadBool(Ports, TEXT("Rail"), Settings.bRailPorts);

	const UConfigPropertySection* Building = Cast<UConfigPropertySection>(Root->SectionProperties.FindRef(TEXT("Building")));
	ReadBool(Building, TEXT("AllowClipping"), Settings.bAllowClipping);
	return true;
}
