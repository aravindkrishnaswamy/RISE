# V2 low-temperature transport source

The V2 generator needs genuine Cantera 3.1.0 evaluations at 250 K and 275 K.
The frozen V1 snapshots start at 300 K and remain unchanged. No extrapolated
or placeholder transport JSON is supplied here.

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

The committed `FireSimulation{Methane,Propane,Wood}V2RecordData.inc` files are
explicitly generated with `--v2 --v2-thermo-only`. They contain fuel, gas, and
aerosol thermochemistry plus three-stream conservation certificates. They do
not contain transport records, have preview status, and are not bound into the
V1 runtime. Removing `--v2-thermo-only` requires the actual sidecar. Its absence
is an error, never a substitution of invented data.

V2-only 250–300 K continuation segments are explicitly labeled mathematical
models, including graphite, whose frozen source also starts at 300 K. Water's
373.15–500 K Hermite bridge joins heat capacity and its derivative; the
1000 K NASA join preserves the original coefficients and continuous sensible
enthalpy rather than refitting the source's small heat-capacity mismatch.
