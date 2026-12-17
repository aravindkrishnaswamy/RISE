#include "ParcelDeposition.h"
#include "../../Utilities/FireProductionAdvection.h"
#include <algorithm>
#include <cmath>
#include <limits>

namespace RISE {
namespace Simulation {
namespace Parcels {
namespace {
bool DomainCells(const GridDomain& domain, std::size_t& cells, std::string& error)
{
	if (!(domain.cellWidth > 0) || !std::isfinite(domain.cellWidth)) {
		error = "parcel grid cell width must be finite and positive";
		return false;
	}
	cells = 1;
	for (unsigned a = 0; a < 3; ++a) {
		if (!std::isfinite(domain.origin[a]) || domain.dimensions[a] == 0 ||
		    cells > std::numeric_limits<std::uint32_t>::max() / domain.dimensions[a]) {
			error = "parcel grid domain is invalid or exceeds 32-bit cell indices";
			return false;
		}
		cells *= domain.dimensions[a];
	}
	return true;
}
bool ValidState(const ParcelState& state, std::string& error)
{
	const auto n = state.Size();
	if (n > std::numeric_limits<std::uint32_t>::max() || state.mass.size() != n ||
	    state.specificEnthalpy.size() != n || state.multiplicity.size() != n) {
		error = "parcel SoA sizes do not match";
		return false;
	}
	for (unsigned a = 0; a < 3; ++a)
		if (state.position[a].size() != n || state.velocity[a].size() != n) {
			error = "parcel vector SoA sizes do not match";
			return false;
		}
	for (std::size_t i = 0; i < n; ++i) {
		if ((i && state.ids[i] <= state.ids[i - 1]) || !std::isfinite(state.mass[i]) || state.mass[i] < 0 ||
		    !std::isfinite(state.specificEnthalpy[i]) || !std::isfinite(state.multiplicity[i]) ||
		    state.multiplicity[i] < 1) {
			error =
			    "parcel state requires ordered unique IDs, nonnegative finite mass and multiplicity at least one";
			return false;
		}
		for (unsigned a = 0; a < 3; ++a)
			if (!std::isfinite(state.position[a][i]) || !std::isfinite(state.velocity[a][i])) {
				error = "parcel position and velocity must be finite";
				return false;
			}
	}
	return true;
}
}

// The gather and conservative scatter use exactly the same normalized
// stencil. Clamped faces keep the entire contribution in the domain.
bool CellStencil(const GridDomain& domain, const Vec3& position, ParcelStencil& stencil, std::string& error)
{
	std::array<std::uint32_t, 3> lo{}, hi{};
	Vec3 fraction{};
	for (unsigned a = 0; a < 3; ++a) {
		double coordinate = 0;
		if (domain.affineVolume > 0) {
			for (unsigned k = 0; k < 3; ++k)
				coordinate += domain.inverse[3 * a + k] * (position[k] - domain.origin[k]);
		} else
			coordinate = (position[a] - domain.origin[a]) / domain.cellWidth;
		if (!std::isfinite(coordinate)) {
			error = "parcel grid coordinate overflow";
			return false;
		}
		const double clamped = std::clamp(coordinate, 0.0, double(domain.dimensions[a] - 1));
		lo[a] = static_cast<std::uint32_t>(std::floor(clamped));
		hi[a] = std::min(lo[a] + 1, domain.dimensions[a] - 1);
		fraction[a] = clamped - lo[a];
	}
	stencil = {};
	for (unsigned octant = 0; octant < 8; ++octant) {
		std::array<std::uint32_t, 3> index{};
		double w = 1;
		for (unsigned a = 0; a < 3; ++a) {
			const bool high = (octant & (1u << a)) != 0;
			index[a] = high ? hi[a] : lo[a];
			w *= high ? fraction[a] : 1 - fraction[a];
		}
		if (w == 0) continue;
		const auto cell =
		    static_cast<std::uint32_t>(index[0] + std::size_t(domain.dimensions[0]) *
			                                          (index[1] + std::size_t(domain.dimensions[1]) * index[2]));
		unsigned j = 0;
		while (j < stencil.count && stencil.entries[j].cell != cell)
			++j;
		if (j == stencil.count) {
			stencil.entries[j].cell = cell;
			++stencil.count;
		}
		stencil.entries[j].weight += w;
	}
	std::sort(stencil.entries.begin(), stencil.entries.begin() + stencil.count,
	          [](const CellWeight& a, const CellWeight& b) { return a.cell < b.cell; });
	double sum = 0;
	unsigned largest = 0;
	for (unsigned j = 0; j < stencil.count; ++j) {
		sum += stencil.entries[j].weight;
		if (stencil.entries[j].weight > stencil.entries[largest].weight) largest = j;
	}
	// Correct only the accumulation roundoff; no duplicate octant enters the CSR.
	stencil.entries[largest].weight += 1 - sum;
	return true;
}

bool BuildDepositionCSR(const GridDomain& domain, const ParcelState& state, DepositionCSR& out, std::string& error)
{
	std::size_t cells = 0;
	if (!DomainCells(domain, cells, error) || !ValidState(state, error)) return false;
	DepositionCSR candidate;
	candidate.stencils.resize(state.Size());
	candidate.offsets.assign(cells + 1, 0);
	for (std::size_t p = 0; p < state.Size(); ++p) {
		auto& stencil = candidate.stencils[p];
		const Vec3 position{{state.position[0][p], state.position[1][p], state.position[2][p]}};
		if (!CellStencil(domain, position, stencil, error)) return false;
		for (unsigned j = 0; j < stencil.count; ++j) {
			candidate.pairs.push_back({stencil.entries[j].cell, static_cast<std::uint32_t>(p)});
			++candidate.offsets[std::size_t(stencil.entries[j].cell) + 1];
		}
	}
	std::sort(candidate.pairs.begin(), candidate.pairs.end(), [](const CellParcelPair& a, const CellParcelPair& b) {
		return a.cell < b.cell || (a.cell == b.cell && a.parcel < b.parcel);
	});
	for (std::size_t c = 1; c < candidate.offsets.size(); ++c)
		candidate.offsets[c] += candidate.offsets[c - 1];
	out = std::move(candidate);
	return true;
}

Vec3 CommitParcelMomentum(const Parcel& before, double finalMass, const MediumSample& medium, double dt,
                          const DragFactors& drag, double momentumTheta, const Vec3& gravityImpulse)
{
	Vec3 result{};
	if (finalMass == 0) return result;
	const double alpha = momentumTheta * drag.phi2;
	const double remaining = 1 - alpha;
	for (unsigned a = 0; a < 3; ++a) {
		const double relaxed =
		    before.velocity[a] + momentumTheta * (medium.velocity[a] - before.velocity[a]) * drag.e1;
		if (finalMass <= before.mass)
			result[a] = finalMass * (relaxed + remaining * medium.gravity[a] * dt);
		else
			result[a] = before.mass * relaxed + (finalMass - before.mass) * medium.velocity[a] +
			            remaining * (remaining * gravityImpulse[a] + alpha * finalMass * medium.gravity[a] * dt);
	}
	return result;
}

namespace {
constexpr double Pi = 3.141592653589793238462643383279502884;
constexpr double MacroBudgetFraction = 0.45;

double WeightFor(const ParcelStencil& stencil, std::uint32_t cell)
{
	for (unsigned i = 0; i < stencil.count; ++i)
		if (stencil.entries[i].cell == cell) return stencil.entries[i].weight;
	return 0;
}
bool ValidMedium(const MediumSample& m)
{
	if (!(m.temperature >= 200 && m.temperature <= 5000) || !(m.density > 0) || !(m.cp > 0) || !(m.molarMass > 0) ||
	    !(m.pressure > 0) || !(m.viscosity > 0) || !(m.conductivity >= 0) || !(m.diffusivity >= 0) ||
	    !(m.radiationG >= 0) || !(m.vaporMassFraction >= 0 && m.vaporMassFraction <= 1))
		return false;
	for (double value : {m.temperature, m.density, m.cp, m.molarMass, m.pressure, m.viscosity, m.conductivity,
	                     m.diffusivity, m.radiationG, m.vaporMassFraction})
		if (!std::isfinite(value)) return false;
	for (unsigned a = 0; a < 3; ++a)
		if (!std::isfinite(m.velocity[a]) || !std::isfinite(m.gravity[a])) return false;
	return true;
}
MediumSample Interpolate(const ParcelStencil& stencil, const std::vector<CellShadow>& cells)
{
	const auto& anchor = cells[stencil.entries[0].cell].medium;
	MediumSample m = anchor;
	double MediumSample::* const fields[] = {&MediumSample::temperature,     &MediumSample::density,
	                                         &MediumSample::molarMass,       &MediumSample::vaporMassFraction,
	                                         &MediumSample::pressure,        &MediumSample::viscosity,
	                                         &MediumSample::conductivity,    &MediumSample::cp,
	                                         &MediumSample::diffusivity,     &MediumSample::radiationG,
	                                         &MediumSample::carrierMolarMass};
	for (unsigned j = 1; j < stencil.count; ++j) {
		const auto& w = stencil.entries[j];
		const auto& c = cells[w.cell].medium;
		for (auto field : fields)
			m.*field += w.weight * (c.*field - anchor.*field);
		for (unsigned a = 0; a < 3; ++a) {
			m.velocity[a] += w.weight * (c.velocity[a] - anchor.velocity[a]);
			m.gravity[a] += w.weight * (c.gravity[a] - anchor.gravity[a]);
		}
	}
	return m;
}
double SurfaceFraction(const SubstanceRecord& substance, double temperature, double liquidFraction,
                       const MediumSample& cell)
{
	const double x =
	    std::clamp(substance.SaturationPressure(temperature, liquidFraction) / cell.pressure, 0.0, 1.0);
	return (x * substance.molarMass) / (x * substance.molarMass + (1 - x) * cell.carrierMolarMass);
}
double ReferenceEnergy(const SubstanceRecord& substance, const CellShadow& cell, double temperature)
{
	return cell.carrierHeatCapacity * (temperature - cell.anchorTemperature) +
	       (substance.hasVaporPhase ? cell.vaporDensity * (substance.VaporEnthalpy(temperature) -
	                                                       substance.VaporEnthalpy(cell.anchorTemperature))
	                                : 0);
}
bool RefreshTemperature(const SubstanceRecord& substance, CellShadow& cell, std::string& error)
{
	if (!(cell.anchorEnergy >= 0) || !std::isfinite(cell.anchorEnergy)) {
		error = "parcel shadow energy fell below its frozen anchor";
		return false;
	}
	double temperature = cell.anchorTemperature;
	if (cell.anchorEnergy > 0) {
		double lo = cell.anchorTemperature, hi = substance.maximumTemperature;
		if (ReferenceEnergy(substance, cell, hi) < cell.anchorEnergy) {
			error = "parcel shadow temperature exceeds thermodynamic domain";
			return false;
		}
		for (unsigned k = 0; k < 80; ++k) {
			const double mid = lo + (hi - lo) * 0.5;
			if (mid == lo || mid == hi) break;
			if (ReferenceEnergy(substance, cell, mid) < cell.anchorEnergy)
				lo = mid;
			else
				hi = mid;
		}
		temperature = lo + (hi - lo) * 0.5;
	}
	cell.medium.temperature = temperature;
	const double capacity = cell.carrierHeatCapacity +
	                        (substance.hasVaporPhase ? cell.vaporDensity * substance.VaporCp(temperature) : 0);
	if (!(capacity > 0) || !std::isfinite(capacity)) {
		error = "parcel shadow gas heat capacity is not positive";
		return false;
	}
	cell.medium.cp = capacity / cell.medium.density;
	// This exact endpoint branch is the removable singularity at T == T_anchor.
	cell.secantCapacity = temperature == cell.anchorTemperature
	                          ? capacity
	                          : cell.anchorEnergy / (temperature - cell.anchorTemperature);
	cell.minimumCapacity = cell.carrierHeatCapacity;
	return true;
}
Vec3 ExactGravityImpulse(const SubstanceRecord& substance, double oldMass, double newMass, double dt,
                         const Vec3& gravity)
{
	const double a = ParcelRadius(substance, oldMass), b = ParcelRadius(substance, newMass);
	if (a + b == 0) return {};
	const double a2 = a * a, b2 = b * b;
	const double meanMass = (4.0 / 3.0) * Pi * substance.density * (2.0 / 5.0) *
	                        (a2 * a2 + a2 * a * b + a2 * b2 + a * b2 * b + b2 * b2) / (a + b);
	Vec3 result{};
	for (unsigned k = 0; k < 3; ++k)
		result[k] = gravity[k] * meanMass * dt;
	return result;
}
bool FiniteLedger(const CellLedger& v)
{
	for (double value : {v.mass, v.enthalpy, v.radiationNet, v.radiationEmission, v.absorption})
		if (!std::isfinite(value)) return false;
	for (double value : v.momentum)
		if (!std::isfinite(value)) return false;
	return true;
}
}

bool InitializeCellShadows(const SubstanceRecord& substance, std::vector<CellShadow>& cells, double headFloor,
                           std::string& error, const bool fireCoupled)
{
	if (!substance.Validate(error)) return false;
	if (!std::isfinite(headFloor) || headFloor < substance.minimumTemperature ||
	    headFloor > substance.maximumTemperature) {
		error = "parcel headroom floor is outside the substance temperature domain";
		return false;
	}
	const double minCarrierW = fireCoupled ? 16.0 : 2.0;
	const double maxCarrierW = fireCoupled ? 45.0 : 200.0;
	auto candidate = cells;
	for (auto& cell : candidate) {
		if (!ValidMedium(cell.medium)) {
			error = "parcel medium state is nonphysical or nonfinite";
			return false;
		}
		if (fireCoupled && !(cell.medium.molarMass >= 16.0 && cell.medium.molarMass <= 45.0)) {
			error = "fire-coupled parcel medium molar mass must lie in [16, 45] kg/kmol";
			return false;
		}
		cell.anchorTemperature = std::min(cell.medium.temperature, headFloor);
		cell.vaporDensity = substance.hasVaporPhase ? cell.medium.density * cell.medium.vaporMassFraction : 0;
		cell.carrierHeatCapacity =
		    cell.medium.density * cell.medium.cp -
		    (substance.hasVaporPhase ? cell.vaporDensity * substance.VaporCp(cell.medium.temperature) : 0);
		if (!(cell.carrierHeatCapacity >= 0) || !std::isfinite(cell.carrierHeatCapacity)) {
			error = "parcel gas heat capacity is inconsistent with its vapor fraction";
			return false;
		}
		if (substance.hasVaporPhase)
			cell.medium.carrierMolarMass = CarrierMolarMass(
			    cell.medium.molarMass, cell.medium.vaporMassFraction, substance.molarMass,
			    28.97, minCarrierW, maxCarrierW);
		cell.anchorEnergy = ReferenceEnergy(substance, cell, cell.medium.temperature);
		cell.headroom = cell.anchorEnergy;
		cell.remainingThermalBudget = MacroBudgetFraction * cell.headroom;
		cell.macroDivIntegral = 0;
		cell.macroElapsed = 0;
		cell.initialized = true;
		if (!RefreshTemperature(substance, cell, error)) return false;
	}
	cells = std::move(candidate);
	return true;
}

bool AdvanceDepositedParcels(const SubstanceRecord& substance, const GridDomain& domain, ParcelState& state,
                             std::vector<CellShadow>& cells, double substep, double macroStep,
                             std::vector<CellLedger>& ledger, unsigned workers, std::string& error,
                             const std::vector<double>& birthLag, const bool fireCoupled)
{
	std::size_t count = 0;
	if (!DomainCells(domain, count, error) || !ValidState(state, error) || !substance.Validate(error)) return false;
	if (cells.size() != count || (ledger.size() != count && !ledger.empty())) {
		error = "parcel grid, shadow and ledger sizes disagree";
		return false;
	}
	if (workers == 0 || !std::isfinite(substep) || !std::isfinite(macroStep) || !(substep > 0) ||
	    !(macroStep > 0) || !std::isfinite(state.macroElapsed) || state.macroElapsed < 0 ||
	    substep > macroStep - state.macroElapsed) {
		error = "parcel step must fit the remaining positive macro interval";
		return false;
	}
	const bool finalSubstep = substep == macroStep - state.macroElapsed;
	const auto n = state.Size();
	if (!birthLag.empty() && birthLag.size() != n) {
		error = "parcel birth lags must cover every parcel";
		return false;
	}
	for (double lag : birthLag)
		if (!(lag >= 0 && lag < substep)) {
			error = "a parcel birth lag must lie inside its substep";
			return false;
		}
	// The time parcel p is alive in this substep.
	const auto stepOf = [&](std::size_t p) { return birthLag.empty() ? substep : substep - birthLag[p]; };
	for (const auto& cell : cells)
		if (!cell.initialized || !ValidMedium(cell.medium) || cell.macroElapsed != state.macroElapsed ||
		    !(cell.remainingThermalBudget >= 0) || !std::isfinite(cell.remainingThermalBudget)) {
			error = "parcel shadows must be initialized once at the macro-step boundary";
			return false;
		}
	for (std::size_t c = 1; c < count; ++c)
		if (cells[c].medium.gravity != cells[0].medium.gravity) {
			error = "parcel deposition requires one uniform gravitational acceleration";
			return false;
		}
	DepositionCSR csr;
	if (!BuildDepositionCSR(domain, state, csr, error)) return false;
	auto nextState = state;
	auto nextCells = cells;
	auto nextLedger = ledger;
	if (nextLedger.empty()) nextLedger.resize(count);
	if (state.macroElapsed == 0) {
		nextState.macroStartMass = state.mass;
		nextState.macroBirthOffset.clear();
		// The substep starts the macro step, so a newborn's lag is its macro birth offset.
		for (std::size_t p = 0; p < birthLag.size(); ++p)
			if (birthLag[p] > 0) {
				nextState.macroBirthOffset.resize(n, 0);
				nextState.macroBirthOffset[p] = birthLag[p];
			}
		for (auto& axis : nextState.macroGravityImpulse)
			axis.assign(n, 0);
		nextState.macroDepositedMass.clear();
		for (auto& axis : nextState.macroDepositedRemainingGravity)
			axis.clear();
	} else {
		if ((!state.macroBirthOffset.empty() && state.macroBirthOffset.size() != n) ||
		    state.macroStartMass.size() != n) {
			error = "parcel macro start masses are missing";
			return false;
		}
		for (const auto& axis : state.macroGravityImpulse)
			if (axis.size() != n) {
				error = "parcel macro gravity history is missing";
				return false;
			}
		if (!nextState.macroDepositedMass.empty() && nextState.macroDepositedMass.size() < n)
			nextState.macroDepositedMass.resize(n, 0.0);
		for (auto& axis : nextState.macroDepositedRemainingGravity)
			if (!axis.empty() && axis.size() < n) axis.resize(n, 0.0);
	}
	const double volume = domain.Volume();
	if (!(volume > 0) || !std::isfinite(volume)) {
		error = "parcel cell volume overflow or underflow";
		return false;
	}
	std::vector<ParcelStep> trial(n);
	std::vector<MediumSample> medium(n);
	// Parallelize disjoint parcel trials; every cell reduction remains ID-ordered.
	FireProductionCPUParallelScope parallelScope(workers);
	FireProductionCPUFirstFailure failure;
	FireProductionCPUParallelFor(
	    n,
	    [&](std::size_t begin, std::size_t end) {
		    for (std::size_t p = begin; p < end; ++p) {
			    medium[p] = Interpolate(csr.stencils[p], cells);
			    const auto before = state.Get(p);
			    if (before.mass == 0) {
				    trial[p].parcel = before;
				    continue;
			    }
			    std::string detail;
			    if (!AdvanceParcel(substance, before, medium[p], stepOf(p), trial[p], detail)) {
				    failure.Record(p, detail);
				    break;
			    }
		    }
	    },
	    32);
	if (failure.Failed()) {
		error = failure.Message();
		return false;
	}
	std::vector<double> evaporationScale(count, 1), condensationScale(count, 1);
	if (substance.hasVaporPhase)
		for (std::size_t c = 0; c < count; ++c) {
			double evaporated = 0, condensed = 0, maximumTemperature = 0, minimumEquilibrium = 0;
			bool hasCondensation = false;
			const auto& cell = cells[c];
			const double carrierDensity = std::max(0.0, cell.medium.density - cell.vaporDensity);
			for (std::size_t q = csr.offsets[c]; q < csr.offsets[c + 1]; ++q) {
				const auto p = csr.pairs[q].parcel;
				const double w = WeightFor(csr.stencils[p], static_cast<std::uint32_t>(c));
				const double gasMass = -state.multiplicity[p] * w * (trial[p].parcel.mass - state.mass[p]) / volume;
				double fraction = 0;
				// Burnout clears extensive state, but it must not turn a sub-boiling
				// thermal endpoint into the boiling plateau through the zero-h sentinel.
				const double temperature = trial[p].temperature;
				if (trial[p].parcel.mass > 0)
					substance.TemperatureFromEnthalpy(trial[p].parcel.specificEnthalpy, fraction);
				if (gasMass > 0) {
					evaporated += gasMass;
					maximumTemperature = std::max(maximumTemperature, temperature);
				} else if (gasMass < 0) {
					condensed -= gasMass;
					const double y = SurfaceFraction(substance, temperature, fraction, cell.medium);
					const double equilibrium = carrierDensity * y / (1 - std::min(0.999, y));
					if (!hasCondensation || equilibrium < minimumEquilibrium) minimumEquilibrium = equilibrium;
					hasCondensation = true;
				}
			}
			if (condensed > 0) {
				const double available = std::min(MacroBudgetFraction * cell.vaporDensity,
				                                  std::max(0.0, cell.vaporDensity - minimumEquilibrium));
				condensationScale[c] = std::min(1.0, available / condensed);
			}
			if (evaporated > 0 && maximumTemperature < substance.boilingTemperature) {
				const double capTemperature = std::max(cell.medium.temperature, maximumTemperature);
				const double capLiquidFraction = substance.phase == SubstancePhase::MeltableSolid &&
				                                         capTemperature < substance.meltingTemperature
				                                     ? 0
				                                     : 1;
				const double y = SurfaceFraction(substance, capTemperature, capLiquidFraction, cell.medium);
				const double available =
				    std::max(0.0, carrierDensity * y / (1 - std::min(0.999, y)) - cell.vaporDensity);
				evaporationScale[c] = std::min(1.0, available / evaporated);
			}
		}
	// Stage 2A locks the mass, then delegates the one-time phase trim and the
	// unconditional dual-endpoint/root dispatch to the common parcel heat kernel.
	for (std::size_t p = 0; p < n; ++p) {
		if (state.mass[p] == 0) continue;
		const double delta = trial[p].parcel.mass - state.mass[p];
		double theta = 1;
		for (unsigned j = 0; j < csr.stencils[p].count; ++j) {
			const auto c = csr.stencils[p].entries[j].cell;
			theta = std::min(theta, delta > 0 ? condensationScale[c] : evaporationScale[c]);
		}
		if (theta < 1 && delta != 0) {
			const double locked = state.mass[p] + theta * delta;
			if (!ReevaluateParcelHeat(substance, state.Get(p), medium[p], stepOf(p), locked, trial[p], error))
				return false;
		}
	}
	std::vector<double> thermalScale(count, 1);
	for (std::size_t c = 0; c < count; ++c) {
		double demand = 0;
		double posDivDemand = 0, negDivDemand = 0;
		const double hv = substance.hasVaporPhase ? substance.VaporEnthalpy(cells[c].anchorTemperature) : 0;
		const double hvGas = substance.hasVaporPhase ? substance.VaporEnthalpy(cells[c].medium.temperature) : 0;
		const double ctGas = cells[c].medium.density * cells[c].medium.cp;
		const double molarFactor =
		    (substance.hasVaporPhase && cells[c].medium.density > 0 && substance.molarMass > 0)
		        ? (cells[c].medium.molarMass / (cells[c].medium.density * substance.molarMass))
		        : 0.0;
		const double thermalDivDenom = ctGas * cells[c].medium.temperature;
		for (std::size_t q = csr.offsets[c]; q < csr.offsets[c + 1]; ++q) {
			const auto p = csr.pairs[q].parcel;
			const double w = WeightFor(csr.stencils[p], static_cast<std::uint32_t>(c));
			const double dm = -(trial[p].parcel.mass - state.mass[p]);
			const double dh = -(trial[p].parcel.mass * trial[p].parcel.specificEnthalpy -
			                    state.mass[p] * state.specificEnthalpy[p] - trial[p].radiationEnergy);
			const double nw = state.multiplicity[p] * w / volume;
			demand += nw * std::max(0.0, -(dh - dm * hv));
			if (fireCoupled) {
				const double dRho = nw * dm;
				const double dH = nw * dh;
				const double divP = dRho * molarFactor +
				                    (thermalDivDenom > 0 ? ((dH - dRho * hvGas) / thermalDivDenom) : 0.0);
				if (divP > 0) posDivDemand += divP;
				else if (divP < 0) negDivDemand -= divP;
			}
		}
		if (demand > 0) thermalScale[c] = std::min(1.0, cells[c].remainingThermalBudget / demand);
		if (fireCoupled) {
			const double remPos = std::max(0.0, MacroBudgetFraction - cells[c].macroDivIntegral);
			const double remNeg = std::max(0.0, MacroBudgetFraction + cells[c].macroDivIntegral);
			if (posDivDemand > 0) thermalScale[c] = std::min(thermalScale[c], remPos / posDivDemand);
			if (negDivDemand > 0) thermalScale[c] = std::min(thermalScale[c], remNeg / negDivDemand);
		}
	}
	std::vector<double> floorScale(n, 1), effectiveDt(n, substep), dragRatio(n, 0);
	std::vector<Vec3> gravity(n);
	std::vector<DragFactors> drag(n);
	for (std::size_t p = 0; p < n; ++p) {
		double theta = 1;
		for (unsigned j = 0; j < csr.stencils[p].count; ++j)
			theta = std::min(theta, thermalScale[csr.stencils[p].entries[j].cell]);
		floorScale[p] = theta;
		auto after = trial[p].parcel;
		if (theta == 0)
			after = state.Get(p);
		else if (theta < 1) {
			after.mass = state.mass[p] + theta * (after.mass - state.mass[p]);
			// Equivalent extensive interpolation, expressed as a convex specific
			// enthalpy blend so an endpoint at the temperature floor stays inside it.
			const double fraction =
			    after.mass > 0 ? std::clamp(theta * trial[p].parcel.mass / after.mass, 0.0, 1.0) : 0;
			after.specificEnthalpy = state.specificEnthalpy[p] +
			                         fraction * (trial[p].parcel.specificEnthalpy - state.specificEnthalpy[p]);
		}
		if (after.mass == 0) after.specificEnthalpy = 0;
		nextState.Set(p, after);
		effectiveDt[p] = after.mass == 0 ? trial[p].aliveTime : stepOf(p);
		gravity[p] = ExactGravityImpulse(substance, state.mass[p], after.mass, effectiveDt[p], medium[p].gravity);
		if (after.mass > 0) {
			const double radius = ParcelRadius(substance, after.mass);
			const double tau = 2 * substance.density * radius * radius / (9 * medium[p].viscosity);
			if (!(tau > 0) || !std::isfinite(tau)) {
				error = "parcel drag relaxation time is invalid";
				return false;
			}
			const double x = effectiveDt[p] / tau;
			if (!std::isfinite(x)) {
				error = "parcel drag step ratio overflow";
				return false;
			}
			dragRatio[p] = x;
			drag[p] = EvaluateDragFactors(x);
		} else
			drag[p] = {1, 1};
	}
	std::vector<double> momentumScale(count, 1);
	for (std::size_t c = 0; c < count; ++c) {
		double gasMass = 0, loading = 0;
		for (std::size_t q = csr.offsets[c]; q < csr.offsets[c + 1]; ++q) {
			const auto p = csr.pairs[q].parcel;
			const double nw =
			    state.multiplicity[p] * WeightFor(csr.stencils[p], static_cast<std::uint32_t>(c)) / volume;
			gasMass -= nw * (nextState.mass[p] - state.mass[p]);
			if (nextState.mass[p] > 0) loading += nw * std::max(state.mass[p], nextState.mass[p]) * drag[p].e1;
		}
		const double density = std::min(cells[c].medium.density, cells[c].medium.density + gasMass);
		if (!(density > 0)) {
			error = "parcel condensation exhausted gas density";
			return false;
		}
		momentumScale[c] = 1 / (1 + loading / density);
	}
	for (std::size_t p = 0; p < n; ++p) {
		double theta = 1;
		for (unsigned j = 0; j < csr.stencils[p].count; ++j)
			theta = std::min(theta, momentumScale[csr.stencils[p].entries[j].cell]);
		auto after = nextState.Get(p);
		const auto before = state.Get(p);
		const auto momentum =
		    CommitParcelMomentum(before, after.mass, medium[p], effectiveDt[p], drag[p], theta, gravity[p]);
		for (unsigned a = 0; a < 3; ++a) {
			after.velocity[a] = after.mass > 0 ? momentum[a] / after.mass : 0;
			if (after.mass == 0)
				after.position[a] = trial[p].parcel.position[a];
			else {
				// Use the endpoint-radius Stokes trajectory for both mass signs.
				// Infinitesimal condensation must not select a trapezoid that loses
				// half a settling step when dt >> tau.
				const double x = dragRatio[p];
				const double decayIntegral = x > 0 ? drag[p].e1 / x : 1;
				const double gravityIntegral = x > 0 ? drag[p].phi2 / x : 0.5;
				after.position[a] =
				    before.position[a] +
				    effectiveDt[p] *
				        ((1 - theta) * before.velocity[a] +
						 theta * (before.velocity[a] * decayIntegral + medium[p].velocity[a] * drag[p].phi2) +
						 medium[p].gravity[a] * effectiveDt[p] * (0.5 * (1 - theta) + theta * gravityIntegral));
			}
			nextState.macroGravityImpulse[a][p] += gravity[p][a];
		}
		nextState.Set(p, after);
	}
	for (std::size_t c = 0; c < count; ++c) {
		CellLedger increment;
		double thermalSpent = 0;
		const double hv = substance.hasVaporPhase ? substance.VaporEnthalpy(cells[c].anchorTemperature) : 0;
		for (std::size_t q = csr.offsets[c]; q < csr.offsets[c + 1]; ++q) {
			const auto p = csr.pairs[q].parcel;
			const double nw =
			    state.multiplicity[p] * WeightFor(csr.stencils[p], static_cast<std::uint32_t>(c)) / volume;
			const double theta = floorScale[p];
			const auto& step = trial[p];
			const double dm = -(nextState.mass[p] - state.mass[p]);
			const double dh = -(nextState.mass[p] * nextState.specificEnthalpy[p] -
			                    state.mass[p] * state.specificEnthalpy[p] - theta * step.radiationEnergy);
			increment.mass += nw * dm;
			increment.enthalpy += nw * dh;
			thermalSpent += nw * std::max(0.0, -(dh - dm * hv));
			const double areaTime = theta * step.radiationCap * step.aliveTime * substance.absorptionEfficiency *
			                        Pi * step.meanRadiusSquared;
			const double emission = theta * step.emissionEnergy;
			increment.absorption += nw * areaTime;
			increment.radiationEmission += nw * emission;
			increment.radiationNet += nw * (areaTime * cells[c].medium.radiationG - emission);
			for (unsigned a = 0; a < 3; ++a) {
				double impulse = -(nextState.mass[p] * nextState.velocity[a][p] -
				                   state.mass[p] * state.velocity[a][p] - gravity[p][a]);
				if (finalSubstep) {
					const double lifetime =
					    macroStep - (nextState.macroBirthOffset.empty() ? 0 : nextState.macroBirthOffset[p]);
					const double depMass =
					    p < nextState.macroDepositedMass.size() ? nextState.macroDepositedMass[p] : 0.0;
					const double depGrav =
					    p < nextState.macroDepositedRemainingGravity[a].size()
					        ? nextState.macroDepositedRemainingGravity[a][p]
					        : 0.0;
					impulse +=
					    0.5 * (nextState.macroStartMass[p] + nextState.mass[p] + depMass) * medium[p].gravity[a] * lifetime -
					    (nextState.macroGravityImpulse[a][p] + depGrav);
				}
				increment.momentum[a] += nw * impulse;
			}
		}
		if (!FiniteLedger(increment)) {
			error = "parcel ledger overflow";
			return false;
		}
		auto& cell = nextCells[c];
		const double oldDensity = cell.medium.density;
		const double oldTemp = cell.medium.temperature;
		const double oldCt = oldDensity * cell.medium.cp;
		const double oldMolarMass = cell.medium.molarMass;
		const double newDensity = oldDensity + increment.mass;
		if (!(newDensity > 0) || !std::isfinite(newDensity)) {
			error = "parcel shadow gas density is invalid";
			return false;
		}
		if (fireCoupled) {
			const double hvGas = substance.hasVaporPhase ? substance.VaporEnthalpy(oldTemp) : 0;
			const double molarFactor =
			    (substance.hasVaporPhase && oldDensity > 0 && substance.molarMass > 0)
			        ? (oldMolarMass / (oldDensity * substance.molarMass))
			        : 0.0;
			const double thermalDivDenom = oldCt * oldTemp;
			const double deltaDiv =
			    increment.mass * molarFactor +
			    (thermalDivDenom > 0 ? ((increment.enthalpy - increment.mass * hvGas) / thermalDivDenom) : 0.0);
			// The thermal pre-scale above already bounds the committed increment by the
			// remaining two-sided budget (the commit is linear in the same per-parcel scale),
			// so the cap is never a clamp: a violation beyond round-off is a broken budget
			// and fails closed instead of being hidden.
			const double integral = cell.macroDivIntegral + deltaDiv;
			if (!std::isfinite(integral) || std::fabs(integral) > MacroBudgetFraction + 1e-9) {
				error = "fire-coupled parcel macro divergence |dt_macro*S_div| = " + std::to_string(std::fabs(integral)) +
				        " exceeds the 0.45 budget";
				return false;
			}
			cell.macroDivIntegral = integral;
		}
		if (substance.hasVaporPhase) cell.vaporDensity += increment.mass;
		cell.medium.density = newDensity;
		cell.medium.vaporMassFraction = cell.vaporDensity / newDensity;
		if (substance.hasVaporPhase) {
			const double nonVaporDensity = std::max(0.0, oldDensity - cells[c].vaporDensity);
			cell.medium.molarMass = newDensity / (nonVaporDensity / cell.medium.carrierMolarMass +
			                                      cell.vaporDensity / substance.molarMass);
		}
		cell.anchorEnergy += increment.enthalpy - increment.mass * hv;
		cell.remainingThermalBudget = std::max(0.0, cell.remainingThermalBudget - thermalSpent);
		for (unsigned a = 0; a < 3; ++a)
			cell.medium.velocity[a] = (oldDensity * cell.medium.velocity[a] + increment.momentum[a]) / newDensity;
		if (!RefreshTemperature(substance, cell, error)) return false;
		cell.macroElapsed = finalSubstep ? 0 : state.macroElapsed + substep;
		auto& total = nextLedger[c];
		total.mass += increment.mass;
		total.enthalpy += increment.enthalpy;
		total.radiationNet += increment.radiationNet;
		total.radiationEmission += increment.radiationEmission;
		total.absorption += increment.absorption;
		for (unsigned a = 0; a < 3; ++a)
			total.momentum[a] += increment.momentum[a];
		if (!FiniteLedger(total)) {
			error = "parcel accumulated ledger overflow";
			return false;
		}
	}
	nextState.macroElapsed = finalSubstep ? 0 : state.macroElapsed + substep;
	if (!ValidState(nextState, error)) return false;
	state = std::move(nextState);
	cells = std::move(nextCells);
	ledger = std::move(nextLedger);
	return true;
}
}
}
}
