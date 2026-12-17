// Per-droplet conserved state. Multiplicity is applied once, at deposition/publication.
#ifndef RISE_PARCEL_STATE_H
#define RISE_PARCEL_STATE_H
#include <array>
#include <cstdint>
#include <string>
#include <vector>
namespace RISE {
namespace Simulation {
namespace Parcels {
using Vec3 = std::array<double, 3>;
struct Parcel {
	std::uint64_t id = 0;
	Vec3 position{}, velocity{};
	double mass = 0, specificEnthalpy = 0, multiplicity = 1;
};
struct ParcelState {
	std::vector<std::uint64_t> ids;
	std::array<std::vector<double>, 3> position, velocity;
	std::vector<double> mass, specificEnthalpy, multiplicity;
	std::vector<double> macroStartMass;
	// Empty for a population present at the beginning of the macro step.
	// Reconstructed from each stable sequence number and the injection rate.
	std::vector<double> macroBirthOffset;
	std::array<std::vector<double>, 3> macroGravityImpulse;
	// Phase 4 (§6.5): per-parcel deposited mass and remaining-step gravity impulse
	// M_hit * g * (t_n - t_hit) for parcels deposited onto bed/liquid/surface before
	// macroEnd (empty when no parcel has deposited earlier in this macro step).
	std::vector<double> macroDepositedMass;
	std::array<std::vector<double>, 3> macroDepositedRemainingGravity;
	double macroElapsed = 0;
	std::uint64_t nextSequence = 0;
	std::uint64_t breakupBirthCount = 0;
	std::uint8_t producerTag = 0;
	std::size_t Size() const
	{
		return ids.size();
	}
	Parcel Get(std::size_t i) const
	{
		Parcel p;
		p.id = ids[i];
		p.mass = mass[i];
		p.specificEnthalpy = specificEnthalpy[i];
		p.multiplicity = multiplicity[i];
		for (unsigned a = 0; a < 3; ++a) {
			p.position[a] = position[a][i];
			p.velocity[a] = velocity[a][i];
		}
		return p;
	}
	void Set(std::size_t i, const Parcel& p)
	{
		ids[i] = p.id;
		mass[i] = p.mass;
		specificEnthalpy[i] = p.specificEnthalpy;
		multiplicity[i] = p.multiplicity;
		for (unsigned a = 0; a < 3; ++a) {
			position[a][i] = p.position[a];
			velocity[a][i] = p.velocity[a];
		}
	}
	bool Append(Parcel p, std::string& error)
	{
		if (nextSequence >= (1ULL << 56)) {
			error = "parcel sequence exhausted";
			return false;
		}
		p.id = (nextSequence++ << 8) | producerTag;
		ids.push_back(p.id);
		mass.push_back(p.mass);
		specificEnthalpy.push_back(p.specificEnthalpy);
		multiplicity.push_back(p.multiplicity);
		for (unsigned a = 0; a < 3; ++a) {
			position[a].push_back(p.position[a]);
			velocity[a].push_back(p.velocity[a]);
		}
		return true;
	}
};
}
}
}
#endif
