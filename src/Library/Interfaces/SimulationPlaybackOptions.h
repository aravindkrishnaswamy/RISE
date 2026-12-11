#ifndef RISE_SIMULATION_PLAYBACK_OPTIONS_H
#define RISE_SIMULATION_PLAYBACK_OPTIONS_H
namespace RISE {
struct SimulatedPointsGeometryV2Options {
 const char* output="";double timeOffset=0,timeScale=1;
 const char* endPolicy="hold";const char* missingFrame="error";const char* fidelity="preview";
 bool motionBlur=true;double radius=0.001,radiusScale=1;const char* colorAttribute="";
 bool allowAreaLight=false;double areaLightMinTemperatureK=500;const char* temperatureAttribute="temperature";
};
struct SimulatedGridScalarPainterOptions {
 const char* output="";const char* channel="temperature";double timeOffset=0,timeScale=1;
 const char* endPolicy="hold";const char* missingFrame="error";const char* fidelity="preview";
};
}
#endif
