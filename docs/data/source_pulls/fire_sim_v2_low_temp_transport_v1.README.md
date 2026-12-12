# V2 low-temperature transport source

The committed `fire_sim_v2_low_temp_transport_v1.json` contains Cantera 3.1.0
evaluations of viscosity and thermal conductivity at 250 K and 275 K at
101325 Pa. Both temperatures lie below the GRI phase's nominal 300 K
lower bound. These are model evaluations for preview use. The frozen V1
snapshots start at 300 K and remain unchanged.

With Cantera 3.1.0 and the pinned `gri30.yaml` (SHA-256
`06650b1e0ee0012f6903d5328b1bb218cb6007d07f8ebe375d18f24811039345`), extract:

```sh
python3 tools/generate_fire_simulation_records.py \
  --extract-v2-low-temp-transport --gri-yaml /path/to/gri30.yaml \
  docs/data/source_pulls/fire_sim_v2_low_temp_transport_v1.json
```

The extractor records the mechanism hash, pressure, version, and both knots
for every methane/propane/wood transport species, including the fixed
25-mol wood surrogate. The normal generator consumes that JSON via
`--v2-low-temp-transport`; it validates its provenance, species set, temperatures,
and finite positive properties before appending the 109 frozen V1 knots.
Each resulting V2 table has 111 knots and uses a clamped 250–3000 K lookup
subdomain within the 250–5000 K thermodynamic state domain.

The committed `FireSimulation{Methane,Propane,Wood}V2RecordData.inc` files
include transport, fuel, gas and aerosol thermochemistry and three-stream
conservation certificates. They have preview status and remain separate
from the V1 runtime. Both test runners invoke the following suite to check
all three files against the sidecar without a Cantera installation.

```sh
python3 -W error tests/test_fire_simulation_record_generator_v2.py
```

To regenerate a file, pass the corresponding V1 fuel arguments and snapshot
to the generator, add `--v2 --v2-low-temp-transport docs/data/source_pulls/fire_sim_v2_low_temp_transport_v1.json`
and select the V2 output path. The optional `--v2-thermo-only` mode omits
the transport array and cannot reproduce the committed files.

V2-only 250–300 K continuation segments are explicitly labeled mathematical
models, including graphite, whose frozen source also starts at 300 K. Water's
373.15–500 K Hermite bridge joins heat capacity and its derivative; the
1000 K NASA join preserves the original coefficients and continuous sensible
enthalpy rather than refitting the source's small heat-capacity mismatch.
