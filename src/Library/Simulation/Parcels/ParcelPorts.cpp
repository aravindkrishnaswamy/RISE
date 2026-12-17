#include "ParcelPorts.h"
#include "../../Utilities/RISECBOR64.h"
namespace RISE {
namespace Simulation {
namespace Parcels {
PortDeclaration MediumStatePort(bool offers)
{
	PortDeclaration p;
	p.name = "medium_state";
	p.quantity = "medium_state";
	p.units = "SI";
	p.codec = "grid.v1";
	p.offers = offers;
	p.channels = {{"T", "temperature", "K", 1},
	              {"W_g", "molar_mass", "kg/kmol", 1},
	              {"Y_FUEL", "mass_fraction", "1", 1},
	              {"Y_H2O", "mass_fraction", "1", 1},
	              {"k_g", "thermal_conductivity", "W/(m*K)", 1},
	              {"mu_g", "dynamic_viscosity", "Pa*s", 1},
	              {"radiation_G", "irradiance", "W/m2", 1},
	              {"rho_g", "density", "kg/m3", 1},
	              {"u_g", "velocity", "m/s", 3}};
	return p;
}
PortDeclaration ContinuumSourcesPort(bool offers)
{
	PortDeclaration p;
	p.name = "continuum_sources";
	p.quantity = "continuum_sources";
	p.units = "SI";
	p.codec = "grid.v1";
	p.offers = offers;
	p.channels = {{"enthalpy_rate", "enthalpy_rate", "W/m3", 1, true},
	              {"mass_rate_fuel", "mass_rate", "kg/(m3*s)", 1, true},
	              {"mass_rate_h2o", "mass_rate", "kg/(m3*s)", 1, true},
	              {"momentum_rate_x", "momentum_rate", "kg/(m2*s2)", 1, true},
	              {"momentum_rate_y", "momentum_rate", "kg/(m2*s2)", 1, true},
	              {"momentum_rate_z", "momentum_rate", "kg/(m2*s2)", 1, true},
	              {"spray_kappa_abs", "absorption", "1/m", 1, false},
	              {"spray_rad_emit", "emission", "W/m3", 1, false},
	              {"spray_rad_net_rate", "radiation_rate", "W/m3", 1, true}};
	return p;
}
std::string BedDepositionSubstanceDomain(const std::string& substance)
{
	const std::string tag = "RISE bed_deposition substance v1:" + substance;
	return RISECBOR64::SHA256Hex(RISECBOR64::Bytes(tag.begin(), tag.end()));
}
PortDeclaration BedDepositionPort(bool offers, const std::string& substance)
{
	PortDeclaration p;
	p.name = "bed_deposition";
	p.quantity = "bed_deposition";
	p.units = "SI";
	p.codec = "grid.v1";
	p.offers = offers;
	p.channels = {{"enthalpy_rate", "enthalpy_rate", "W/m2", 1, true},
	              {"mass_rate", "mass_rate", "kg/(m2*s)", 1, true},
	              {"momentum_rate", "momentum_rate", "kg/(m*s2)", 3, true}};
	if (!substance.empty()) p.domain = BedDepositionSubstanceDomain(substance);
	return p;
}
PortDeclaration SurfaceDepositionPort(bool offers)
{
	PortDeclaration p = BedDepositionPort(offers);
	p.name = "surface_deposition";
	p.quantity = p.name;
	p.codec = "field.v1";
	p.channels = {{"enthalpy_rate", "enthalpy_rate", "W", 1, true},
	              {"mass_rate", "mass_rate", "kg/s", 1, true},
	              {"momentum_rate", "momentum_rate", "N", 3, true}};
	return p;
}
PortDeclaration LiquidStatePort(bool offers)
{
	PortDeclaration p;
	p.name = "liquid_state";
	p.quantity = "liquid_state";
	p.units = "SI";
	p.codec = "grid.v1";
	p.offers = offers;
	p.channels = {{"phi", "signed_distance", "m", 1, false},
	              {"puddle_flag", "puddle_flag", "1", 1, false},
	              {"velocity", "velocity", "m/s", 3, false}};
	return p;
}
PortDeclaration BreakupParcelsPort(bool offers)
{
	PortDeclaration p;
	p.name = "breakup_parcels";
	p.quantity = "breakup_parcels";
	p.units = "SI";
	p.codec = "points.v1";
	p.offers = offers;
	p.channels = {{"mass", "mass", "kg", 1, false},
	              {"multiplicity", "multiplicity", "1", 1, false},
	              {"temperature", "temperature", "K", 1, false}};
	return p;
}
PortDeclaration LiquidDepositionPort(bool offers)
{
	PortDeclaration p;
	p.name = "liquid_deposition";
	p.quantity = "liquid_deposition";
	p.units = "SI";
	p.codec = "grid.v1";
	p.offers = offers;
	p.channels = {{"enthalpy_rate", "enthalpy_rate", "W/m3", 1, true},
	              {"mass_rate", "mass_rate", "kg/(m3*s)", 1, true},
	              {"momentum_rate", "momentum_rate", "kg/(m2*s2)", 3, true}};
	return p;
}
bool SpeciesRouteIsPredictive(const std::string& a, const std::string& b)
{
	return !a.empty() && a == b;
}
}
}
}
