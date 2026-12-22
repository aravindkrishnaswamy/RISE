#ifndef RISE_FIRE_MEDIUM_V2_OPTIONS_H
#define RISE_FIRE_MEDIUM_V2_OPTIONS_H

#include <cstdint>

namespace RISE
{
	struct FireMediumV2Options
	{
		std::uint32_t version = 1;
		const char* channelCarbon = "carbon";
		const char* channelTemperature = "temperature";
		const char* channelCondensed = nullptr;
		const char* channelReaction = nullptr;
		const char* channelChemCH = nullptr;
		const char* channelChemC2 = nullptr;
		const char* channelChemCO2 = nullptr;
		const char* channelVelocity = nullptr;
		const char* channelSteam = nullptr;
		bool chemModelNone = false;
		double thermalCutoffKelvin = 500.0;
		double chemScale = 1.0;
	};
}
#endif
