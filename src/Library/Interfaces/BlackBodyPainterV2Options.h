#ifndef RISE_BLACK_BODY_PAINTER_OPTIONS_H
#define RISE_BLACK_BODY_PAINTER_OPTIONS_H
namespace RISE {
struct BlackBodyPainterV2Options {
 double temperature=6500.0;
 const char* temperaturePainter=nullptr;
 double lambdaBegin=380.0, lambdaEnd=780.0;
 unsigned int numFreq=40;
 bool normalize=false;
 double scale=1.0;
 const char* units="per_nm";
 double cutoffKelvin=0.0;
};
}
#endif
