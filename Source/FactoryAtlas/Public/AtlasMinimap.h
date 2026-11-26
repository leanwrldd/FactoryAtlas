#pragma once

#include "CoreMinimal.h"

class UWorld;

/**
 * A small Atlas map in a corner of the screen while playing, centred on the player and north up. Drawn by its own
 * FAtlasMapPainter with only the map itself: terrain, buildings, radiation and markers. It takes no input.
 */
namespace Atlas::Minimap
{
	/** Adds the minimap to the world's game viewport. Does nothing on a dedicated server or if it is there already. */
	void Attach(UWorld& World);

	/** Takes it off the viewport again, with the GPU buffers it held. */
	void Detach();
}
