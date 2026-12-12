#ifndef RISE_SIMULATION_PLAYBACK_OPTIONS_H
#define RISE_SIMULATION_PLAYBACK_OPTIONS_H

#include <cstdint>

namespace RISE
{
	struct SimulatedGridScalarPainterOptions
	{
		std::uint32_t version = 1;  // Reject unknown layouts before reading any following field.
		const char* output = "";
		const char* channel = "temperature";
		double timeOffset = 0, timeScale = 1;
		const char* endPolicy = "cache";
		const char* missingFrame = "hold";
		const char* fidelity = "preview";
	};
}

#endif
