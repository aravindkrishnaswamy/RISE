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
	struct SimulatedPointsGeometryV2Options
	{
		//! 1: the fields through temperatureAttribute.  2 (Phase 3): adds the multiplicity fields
		//! below; a version-1 caller's struct ends before them and they are not read.
		std::uint32_t version = 2;
		const char* output = "";
		double timeOffset = 0, timeScale = 1;
		const char* endPolicy = "cache";
		const char* missingFrame = "hold";
		const char* fidelity = "preview";
		bool motionBlur = true;
		double radius = 0.01, radiusScale = 1;
		const char* colorAttribute = "";
		bool allowAreaLight = false;
		double areaLightMinTemperatureK = 500;
		const char* temperatureAttribute = "temperature";
		// Version 2: K_i > 1 super-parcels.  A scalar attribute with each point's multiplicity
		// K >= 1 ("" = none; dispersed.parcels publishes "multiplicity"), and what the frame's
		// radius is: "area" (sqrt(K) times a member's radius: the points.v1 contract for char
		// embers), "volume" (cbrt(K) times: liquid or ice parcels) or "member" (one member's);
		// required with multiplicityAttribute (dispersed.parcels uses both laws by substance).
		// Each point is drawn with radius sqrt(K) r_member: the cross-section and emitting
		// surface of its K members, so a Lambertian emitter's radiant power on the cloud does
		// not depend on how the members are grouped.
		const char* multiplicityAttribute = "";
		const char* multiplicityRadius = "";
	};
}

#endif
