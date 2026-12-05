# Fire Soot Closure Analysis: LSP Rich-Window Formation & Lee–Thring–Beér Oxidation (Phase 1a)

**Status:** Phase 1a implemented as opt-in (`soot_lsp_prefactor` / `RISE_FIRE_SOOT_LSP_PREFACTOR`, keyed only when set; unset leaves `fire.methane` v4 bit-identical). Reviewed 2026-12-05: sound as an opt-in (exact conservation, unset path unchanged), not ready to be the `fire.methane` v5 default. The open problems and what Phase 1b must measure are in §5 "Review findings".

**Related docs:** [FIRE_SMOKE_STATUS.md](FIRE_SMOKE_STATUS.md), [FIRE_SMOKE_DESIGN.md](FIRE_SMOKE_DESIGN.md), [FIRE_SMOKE_SOLVER_SPEC.md](FIRE_SMOKE_SOLVER_SPEC.md).

---

## 1. Problem Statement & Root-Cause Diagnosis of `r272` and `r273`

Two shortcomings in RISE's earlier opt-in soot closures blocked both realistic methane flames and multi-fuel generalization (propane, heptane, wood):

1. **`r272` uniform reaction-yield + `T > 1300 K` mixing-rate oxidation** (`RISE_FIRE_METHANE_SOOT_YIELD`):
   - Forms carbon in strict proportion to primary fuel consumption (`grossCarbonFormed = reacted * y_form`) in every burning cell regardless of local mixture fraction $Z$ or temperature $T$, and oxidizes carbon at full EDC rate $1/\tau_{\text{mix}}$ whenever cell-mean $T > 1300\text{ K}$.
   - In the 25 s tier-8 methane calibration run (`r272_soot/tier8_y030`, `y_form = 0.03`), centerline $Y_{\text{soot}}(z)$ is flat from the burner face (`2.79e-4` at $z = 0.015\text{ m}$ to `2.66e-4` at $0.32\text{ m}$) instead of rising to the NIST 37 cm / 34.5 kW peak (`8.0e-4` at $z = 0.14\text{ m}$) and burning out to `0` by $z = 0.60\text{ m}$; ~41–45% of formed soot escapes unburned.
   - Scaling `y_form` 10× (`0.30`) leaves the escaping share unchanged (~46%)—no radiative smoke-point breakthrough.

2. **`r273` sub-grid flame-sheet oxidation gate** (`RISE_FIRE_SOOT_SHEET_OXIDATION=1`) paired with six-flux soot self-absorption (`RISE_FIRE_SOOT_RADIATIVE_FRACTION_CAP=0.45`, `RISE_FIRE_SOOT_SELF_ABSORPTION=1|2`):
   - Six-flux self-absorption (`rad045_sa`) successfully prevented radiative collapse of sooty flames (`y = 0.30` stays alive at `peak_T = 1476 K`, `hot_vol = 1.52 L` while cooling ~210 K below `y = 0.03` at `peak_T = 1683 K`, `hot_vol = 3.94 L`; [r273_t6_selfabs_summary.txt](data/fire_r273/r273_t6_selfabs_summary.txt)).
   - However, `soot_sheet_oxidation=1` decides oxidation using an *uncooled* adiabatic sub-grid sheet temperature across all burning cells. That dropped methane's escaping share (`55% → 7%`) only by also destroying smoke on heavily sooting fuels (`78% → 10.6%` at `y = 0.30`), defeating radiative smoke-point feedback.

### Direct Diagnostic Proof on Retained Tier-8 Checkpoints

Diagnostic probes over 17 settled frames from the last 10 s of `r272_soot/tier8_y030/checkpoint_history` (`69×69×106`, `dx = 0.03059 m`, $Z_{st} = 0.05517$, evaluated with exact production `BuildOpenStageTransportEvaluations3D` and `ComputeMixingTimeS`) isolated the exact failure mechanism:

| Formation region under `r272` (`reacted * y_form`) | Share of total soot formed | Fate |
|---|---:|---|
| **Lean & cool** ($Z \le Z_{st},\; T \le 1300\text{ K}$) | **54.9%** | Formed on air side of burner rim ($z = 0.015\text{ m}, r = 0.09\text{–}0.12\text{ m}, T = 595\text{–}1144\text{ K}$); half swept radially inward ($u_r \approx -0.7\text{ m/s}$) into the axis at $z = 0.015\text{ m}$ (flattening the base), half lofted up the cool outer shear layer ($T < 1300\text{ K}$) without ever entering an oxidizing zone → **unburned smoke escape**. |
| **Lean & hot** ($Z \le Z_{st},\; T > 1300\text{ K}$) | **13.9%** | Formed outside the rich pyrolysis core (`68.8%` total formed in lean cells). |
| **Rich core** ($Z > Z_{st}$) | **31.2%** | Simultaneously oxidized inside the rich core ($z = 0.08\text{–}0.44\text{ m}, T = 1340\text{–}1558\text{ K}$) at full $1/\tau_{\text{mix}} \approx 26\text{ s}^{-1}$ because coarse-LES residual $Y_{\mathrm{O}_2} \approx 0.02 \gg s_C Y_{\text{soot}} \approx 0.0013$ gives $\theta = 1.0$, suppressing the in-flame peak. |

Radial-axial time-mean structure of the settled tier-8 flame base ($T$ / $Z/Z_{st}$):

| $z$ (m) | $r = 0.00\text{ m}$ | $r = 0.03\text{ m}$ | $r = 0.06\text{ m}$ | $r = 0.09\text{ m}$ | $r = 0.12\text{ m}$ | $r = 0.15\text{ m}$ |
|---:|---:|---:|---:|---:|---:|---:|
| 0.015 | 1226 K / 4.00 | 1364 K / 3.21 | 1614 K / 1.98 | 1144 K / 0.91 | 595 K / 0.39 | 330 K / 0.01 |
| 0.046 | 1284 K / 3.57 | 1446 K / 2.74 | 1560 K / 1.25 | 692 K / 0.26 | 364 K / 0.04 | 315 K / 0.00 |
| 0.076 | 1340 K / 3.16 | 1538 K / 2.18 | 1222 K / 0.62 | 469 K / 0.08 | 328 K / 0.01 | 309 K / 0.00 |
| 0.138 | 1409 K / 2.61 | 1583 K / 1.52 | 901 K / 0.31 | 448 K / 0.06 | 330 K / 0.01 | 307 K / 0.00 |
| 0.199 | 1469 K / 2.09 | 1492 K / 1.22 | 848 K / 0.31 | 480 K / 0.08 | 340 K / 0.01 | 308 K / 0.00 |

In NIST TN 2082e2 ([soot_nist37_species_source.csv](data/fire_r252/soot_nist37_species_source.csv)), measured $Y_{\text{soot}}$ starts low near the burner face ($Z \approx 4.4\,Z_{st}$ at $z = 1\text{ cm}$), climbs steeply across the rich window $Z \in [1.5, 3.0]\,Z_{st}$, peaks right as $Z \to 1.45\,Z_{st}$ ($z = 14\text{ cm}$), and oxidizes monotonically to zero as $Z$ falls below $Z_{st}$ ($z = 20\text{–}60\text{ cm}$).

---

## 2. Physical Model Equations

Implemented in [FireProductionSourceKernel.h](../src/Library/Utilities/FireProductionSourceKernel.h) (`EvaluateMethaneSootLspFormationRateKGPerM3S`, `EvaluateMethaneSootLtbOxidationRatePerS`, `BuildMethaneReactionPacket`, `BuildFrozenMethaneSourcePackets`) and wired to both CPU and Metal via `FireProductionCanonicalSourceAuthority` ([FireProductionSource.cpp](../src/Library/Utilities/FireProductionSource.cpp)) and `fire_simulation` option `soot_lsp_prefactor` ([FireSolver.cpp](../src/Library/Simulation/Fire/FireSolver.cpp), [FireParameterSchema.cpp](../src/Library/Simulation/Fire/FireParameterSchema.cpp)).

### 2.1 Rich-Window Laminar Smoke Point (LSP) Soot Formation

Adapted from Yao, Zhang, Nadjai, Beji & Delichatsios (2011), Beji et al. (2011), Lautenberger et al. (2005), and Chatterjee et al. (2011). The smoke-point scaling, the $\rho^2 T^{2.25}\exp(-2000/T)$ dependence and a rich window scaled by $Z_{st}$ come from that family; the parabolic window shape $4u(1-u)$, the $T/1500\text{ K}$ normalisation and the partial-oxidation stoichiometry (§3) are choices made here, and the published rate form was not re-checked against the papers in the Phase 1a review. Soot forms strictly inside ignited (`step.primaryEligible`), hot ($T > T_{\min} = 1000\text{ K}$), fuel-rich cells within a normalized mixture-fraction window scaled by $Z_{st}$:

$$Z_{st} = \frac{Y_{\mathrm{O}_2,\infty}}{Y_{\mathrm{O}_2,\infty} + s_{st}}, \qquad Z_{sf} = 1.5\,Z_{st}, \qquad Z_{so} = 2.8\,Z_{st}$$

$$f(Z) = \begin{cases} 4u(1-u), & u = \dfrac{Z - Z_{sf}}{Z_{so} - Z_{sf}} \in (0, 1) \\[6pt] 0, & \text{otherwise} \end{cases}$$

$$\dot{\omega}_{s,\text{form}} = A_f\,\rho_g^2\,f(Z)\left(\frac{T}{1500\text{ K}}\right)^{2.25}\exp\!\left(-\frac{2000\text{ K}}{T}\right) \qquad [\text{kg}/(\text{m}^3\cdot\text{s})]$$

- **$A_f \propto 1/L_{sp}$** is the single fuel-specific sooting prefactor ($\text{m}^3/(\text{kg}\cdot\text{s})$), inversely proportional to the fuel's measured laminar smoke point height $L_{sp}$ (Tewarson 2002; Markstein 1984; Delichatsios 1994).
- Because the window $[1.5\,Z_{st}, 2.8\,Z_{st}]$ is normalized by $Z_{st}$ (matching Yao et al. 2011's $1.58\,Z_{st} \le Z \le 2.5\text{–}3.0\,Z_{st}$), it transfers across methane ($Z_{st} = 0.0552$), propane ($Z_{st} = 0.0603$), heptane ($Z_{st} = 0.0622$), and wood volatiles ($Z_{st} \approx 0.14\text{–}0.19$) without per-fuel retuning of the window bounds.
- The derivation of the methane value $A_f = 0.68$ is not recorded here. Treat it as a calibration, not a literature constant: methane has no directly measured laminar smoke point (the $0.29\text{ m}$ below is an effective value), and because of the normalisation above $A_f$ is not comparable with published prefactors.
- The rate is zero at $T \le 1000\text{ K}$ and about 20% of its $1500\text{ K}$ value just above, so formation has a step at the temperature cutoff.
- Typical fuel scaling relative to methane ($L_{sp} \approx 0.29\text{ m}$ effective, $A_f \approx 0.68\text{ m}^3/(\text{kg}\cdot\text{s})$): propane ($L_{sp} \approx 0.06\text{–}0.10\text{ m}$, $\sim 3\text{–}5\times$), n-heptane ($L_{sp} \approx 0.015\text{–}0.02\text{ m}$, $\sim 12\text{–}20\times$), wood volatiles ($\sim 8\text{–}15\times$), toluene ($L_{sp} \approx 0.005\text{–}0.01\text{ m}$, $\sim 30\times$).

### 2.2 Lee–Thring–Beér Surface Oxidation

Soot oxidation uses the classical kinetic surface rate of Lee, Thring & Beér (1962) with primary soot spherule diameter $d_p = 20\text{ nm}$ (Köylü & Faeth 1992; typical hydrocarbon/wood range $15\text{–}30\text{ nm}$) and soot material density $\rho_s = 1800\text{ kg/m}^3$ (already pinned in RISE's `SootEmissionDensityKGPerM3` / `FireOpticsPreset`):

$$P_{\mathrm{O}_2,\text{atm}} = \frac{q_{\mathrm{O}_2}\,R_u\,T}{M_{\mathrm{O}_2}\,P_{\text{atm}}}, \qquad R_u = 8314.46261815324\text{ J}/(\text{kmol}\cdot\text{K}), \qquad P_{\text{atm}} = 101{,}325\text{ Pa}$$

$$\dot{\omega}''_{\text{LTB}} = 1.085\times 10^5\,\frac{P_{\mathrm{O}_2,\text{atm}}}{\sqrt{T}}\exp\!\left(-\frac{19{,}780\text{ K}}{T}\right) \qquad [\text{kg}/(\text{m}^2\cdot\text{s})]$$

$$k_{\text{LTB}} = \frac{6}{\rho_s\,d_p}\,\dot{\omega}''_{\text{LTB}} \qquad [\text{s}^{-1}]$$

The per-step oxidation candidate integrates the linear decay exactly (unconditionally positive and bounded for any $\Delta t > 0$):

$$m_{\text{ox}}^0 = \min\!\left(c_{\text{carbon}},\;\frac{q_{\mathrm{O}_2}}{s_C}\right)\left(1 - e^{-k_{\text{LTB}}\,\Delta t}\right)$$

**How this is meant to give Kent & Wagner (1984) smoke-point behaviour (intended mechanism; the coupled evidence in §5 does not yet demonstrate it):**
- At $T = 1500\text{–}1560\text{ K}$ and $X_{\mathrm{O}_2} \approx 0.08$, $k_{\text{LTB}} \approx 70\text{–}110\text{ s}^{-1}$. At the oxygen levels of the soot-forming core (NIST centreline $X_{\mathrm{O}_2} = 0.006\text{–}0.025$; RISE's residual $X_{\mathrm{O}_2} \approx 0.017$) it is $15\text{ s}^{-1}$ at $1500\text{ K}$, $6.5\text{ s}^{-1}$ at $1409\text{ K}$ (tier-8 axis) and $47\text{ s}^{-1}$ at $1650\text{ K}$ (tier-6 axis).
- When heavy soot radiation (coupled via `r273` six-flux self-absorption `soot_self_absorption=2`) cools the flame core by $\sim 200\text{ K}$ ($1500\text{ K} \to 1300\text{ K}$), $\exp(-19{,}780/T)$ drops by $\sim 7.4\times$ (and $> 50\times$ at $1100\text{ K}$), quenching oxidation and producing smoke-point breakthrough naturally.
- Oxidation has no step threshold at $T = 1300\text{ K}$.
- The rate uses the cell-mean temperature and oxygen with no mixing-rate cap. In a coarse rich cell soot and oxygen are segregated below the grid, so this is the same residual-oxygen artefact §1 identifies in `r272`, and being exponential in $T$ it is strongly grid dependent (§5).

---

## 3. Exact Stoichiometry, Conservation & Shared Allocator

Because RISE's 7-species methane set `[\text{CH}_4, \text{O}_2, \text{N}_2, \text{CO}_2, \text{H}_2\text{O}, \text{CO}, \text{C(gr)}]` carries no $\text{H}_2$, decoupled soot formation must stay strictly inside the elemental nullspace of the species-element matrix $E$ (`C, H, O, N`) while never driving $\text{CO}_2$ negative—even when primary complete combustion is zero or small.

Let $\boldsymbol{\nu}_{\text{prim}}$ be `fuel.PrimaryReactionDelta()` (per kg fuel burned to $\text{CO}_2 + \text{H}_2\text{O}$) and $\boldsymbol{\nu}_{\text{ox}}$ be `fuel.SootOxidationDelta()` (per kg $\text{C(gr)}$ oxidized via $\text{C(gr)} + \text{O}_2 \to \text{CO}_2$). Define the fuel's exact carbon mass fraction from the record:

$$y_{C,\text{fuel}} = \frac{\nu_{\text{prim,CO}_2}}{\nu_{\text{ox,CO}_2}} \qquad \left(= \frac{12.011}{16.0425} = 0.748685 \text{ for CH}_4;\; 0.81715 \text{ for C}_3\text{H}_8\right)$$

Forming $1\text{ kg}$ of $\text{C(gr)}$ along the partial-oxidation vector

$$\boldsymbol{\nu}_{\text{form}} = \frac{1}{y_{C,\text{fuel}}}\,\boldsymbol{\nu}_{\text{prim}} - \boldsymbol{\nu}_{\text{ox}}$$

cancels $\text{CO}_2$ **identically** ($\nu_{\text{form,CO}_2} = 0$):
- For $\text{CH}_4$: $\text{CH}_4 + \text{O}_2 \to \text{C(gr)} + 2\,\text{H}_2\text{O}$ (consumes $s_{\text{form,O}_2} = s_{st}/y_{C,\text{fuel}} - s_C = 2.6642\text{ kg O}_2/\text{kg C}$, releases $\text{LHV}/y_C - \Delta h_C = +34.04\text{ MJ/kg C}$).
- For $\text{C}_3\text{H}_8$: $\text{C}_3\text{H}_8 + 2\,\text{O}_2 \to 3\,\text{C(gr)} + 4\,\text{H}_2\text{O}$.
- Generalizes identically to any oxygenated hydrocarbon $\text{C}_x\text{H}_y\text{O}_z$ with $s_{\text{form,O}_2} \ge 0$.
- Checked across all 17 settled tier-8 frames (`dt = 1.6 ms`), the $\text{O}_2$-short formation mass share is **`0.000%`** at $1\times$ (methane), $10\times$ (propane/heptane), and $30\times$ (toluene) rates.

### Shared Fuel & Oxygen Allocator

Given individually bounded candidates $m_{\text{prim}}^0$, $m_{\text{form}}^0 \le \min(\dot{\omega}_{s,\text{form}}\Delta t,\, y_C q_F,\, q_{\mathrm{O}_2}/s_{\text{form,O}_2})$, and $m_{\text{ox}}^0$:

$$D_F = m_{\text{prim}}^0 + \frac{m_{\text{form}}^0}{y_{C,\text{fuel}}}, \qquad \theta_F = \min\!\left(1,\;\frac{q_F}{D_F}\right)$$

$$D_O = s_{st}\,(\theta_F m_{\text{prim}}^0) + s_{\text{form,O}_2}\,(\theta_F m_{\text{form}}^0) + s_C\,m_{\text{ox}}^0, \qquad \theta_O = \min\!\left(1,\;\frac{q_{\mathrm{O}_2}}{D_O}\right)$$

$$m_{\text{prim}} = \theta_O\theta_F m_{\text{prim}}^0, \qquad m_{\text{form}} = \theta_O\theta_F m_{\text{form}}^0, \qquad m_{\text{ox}} = \theta_O m_{\text{ox}}^0, \qquad m_{\text{reacted}} = m_{\text{prim}} + \frac{m_{\text{form}}}{y_{C,\text{fuel}}}$$

Writing `packet.reactedFuelKGPerM3 = m_reacted`, `packet.grossCarbonFormedKGPerM3 = m_form`, `packet.oxidizedCarbonKGPerM3 = m_ox`, with `netOxidized = m_ox - m_form`, satisfies **every existing conservation identity** in `ValidateFrozenMethaneSourcePacketLedger`, `CertifiedBinary32SourcePacket`, and `FireProductionCanonicalSourceAuthority` (shared by both CPU and Metal) to machine precision with zero changes to the ledger or Metal kernels.

---

## 4. Offline 3D Passive-Tracer Benchmark (17 Settled Tier-8 Frames)

The tool and outputs behind this section and the §1 diagnostic tables are not retained in the repository or beside the run outputs, so these numbers could not be re-derived in the Phase 1a review. NIST's burner is 37 cm and 34.5 kW against RISE's 30 cm and 33 kW; heights are compared unscaled.

Steady 3D upwind advection + exact Vreman SGS diffusion + reaction/oxidation solves on the 17-frame settled tier-8 velocity/scalar field, comparing centerline $Y_{\text{soot}}(z)$ against the 11 NIST TN 2082e2 points (`0.01–0.75 m`) and measuring escaping smoke fraction under clean ($T$), moderately cooled ($T_1 = 300 + 0.91(T-300)$, $\approx -105\text{ K}$ at $1450\text{ K}$), and heavily cooled ($T_2 = 300 + 0.82(T-300)$, $\approx -207\text{ K}$, matching `r273` `t6_y300_rad045_sa`) temperature fields:

| Model | Clean Escape | `-105 K` Escape | `-207 K` Escape | Contrast (`-207K`/clean) | $\chi^2/N$ vs NIST | Centerline $Y_{\text{soot}}$ ($\times 10^{-4}$) at $z = 0.01 / 0.06 / 0.14 / 0.20 / 0.30 / 0.45 / 0.60 / 0.75\text{ m}$ |
|---|---:|---:|---:|---:|---:|---|
| **NIST 37 cm (measured)** | ~0% | — | — | — | — | `1.00 / 5.00 / 8.00 / 5.00 / 2.00 / 1.00 / 0.00 / 0.00` |
| `r272` baseline (`y * reacted`, `T>1300`) | 40.7% | — | ~46% | ~1.1× | 18.81 | `3.25 / 2.61 / 1.95 / 1.85 / 1.90 / 1.88 / 1.33 / 1.10` |
| `V1`: Yao-LSP + $\min(1/\tau_{\text{mix}}, k_{\text{LTB}})$ (`20 nm`) | 15.3% | 25.9% | 58.5% | 3.8× | 8.26 | `2.84 / 3.21 / 4.44 / 5.57 / 4.03 / 1.39 / 0.51 / 0.34` |
| **`V2` (Adopted):** Yao-LSP + $k_{\text{LTB}}$ (`20 nm`) | **3.8%** | **21.8%** | **58.5%** | **15.3×** | **6.52** | **`2.70 / 3.31 / 5.00 / 6.56 / 3.92 / 0.72 / 0.18 / 0.12`** |
| `V3` sensitivity: Yao-LSP + $k_{\text{LTB}}$ (`25 nm`) | 6.0% | 28.2% | 64.7% | 10.7× | 7.08 | `2.72 / 3.28 / 4.81 / 6.25 / 4.04 / 0.92 / 0.26 / 0.18` |
| `V4` sensitivity: Yao-LSP + $k_{\text{LTB}}$ (`15 nm`) | 2.0% | 14.8% | 49.8% | 25.0× | 5.78 | `2.64 / 3.34 / 5.27 / 7.01 / 3.73 / 0.50 / 0.10 / 0.07` |

The remaining peak offset ($0.20\text{ m}$ vs NIST $0.14\text{ m}$) tracks RISE's known `r271` near-field entrainment stretch ($Z = 1.5\,Z_{st}$ sits at $0.29\text{ m}$ in RISE tier 8 vs $0.14\text{ m}$ in NIST), and the finite $z = 0.01\text{ m}$ value reflects radial inflow across the `3.06 cm` bottom cell sweeping soot inward from the hot $r = 0.06\text{ m}$ ring.

---

## 5. Coupled Tier-6 A/B Verification (Metal + Six-Flux Soot Self-Absorption)

Four coupled 3D Metal arms were run over a `0.65 s` window (`t = 2.4122 s → 3.0625 s`, 10 VDB frames at `16 Hz` from `2.50 s`, `RISE_FIRE_FAST_MODE=1`, `RISE_FIRE_FLOOR_EMISSIVITY=1`, `RISE_FIRE_SOOT_RADIATIVE_FRACTION_CAP=0.45`, `RISE_FIRE_SOOT_SELF_ABSORPTION=2`) resuming from the settled `r270_floor_radiation/tier6_eps1` step-1466 state re-canonicalized to strict v4 (`max |ΔT| = 9.1e-13 K`, zero initial soot). Artifacts are retained outside git in `/Volumes/SSD/RISE/fire_production_calibration/r273_poor_burn/lsp_phase1a/`.

All four arms completed with zero retries and zero errors, and `~10⁻¹⁰` per-step mass, elemental (`C, H, O, N`), and energy residuals (`tolerance = 1.0e-5`). Those residuals are relative to the whole domain (about 17 kg), which is some 6% of the `A_f = 0.68` soot inventory, so they do not test the soot budget; the packet-level unit tests of §6 do. All four arms share one case record ID: the soot options are not part of the case or source identity (as for `r272`/`r273`), so nothing stops a checkpoint from being resumed under a different closure.

The window starts from zero soot and lasts `0.65 s`, under two puff cycles (about `0.36 s` each). Soot inventory and the flux at `1.0 m` are still rising at the last frame in every arm (control `0.66 → 6.42 mg/s`), so the means below include the filling transient and are not settled values:

| Arm (`cap=0.45, sa=2`) | Wall (s) | End `inv` (mg) | Mean `hot_sh` (`>1300 K`) | Mean `hot_vol` (L) | Mean HRR (kW) | `Tc(0.1/0.3/0.6 m)` (K) | Axis `T(0.06/0.14 m)` (K) | Peak in-flame flux (mg/s) | Mean `z=1.0 m` flux (mg/s) | End `z=1.0 m` flux (mg/s) | **`z1.0/peak`** | Centerline $Y_{\text{soot}}$ ($\times 10^{-4}$) at `0.02 / 0.06 / 0.14 / 0.30 / 0.60 / 0.75 m` |
|---|---:|---:|---:|---:|---:|---|---|---:|---:|---:|---:|---|
| **`r272` `y=0.03` control** | 382 | 7.31 | 0.109 (`0.062` end) | 3.96 | 31.48 | `1386 / 1048 / 706` | `1618 / 1605` | 5.81 | 3.43 | 6.42 | **59.1%** | `4.40 / 4.39 / 4.10 / 3.09 / 1.43 / 1.07` |
| **LSP `A_f = 0.68`** (CH₄) | 419 | **0.28** | **0.581** (`0.452` end) | **4.27** | **31.98** | `1417 / 1073 / 721` | `1655 / 1646` | 0.58 | **0.05** | **0.16** | **8.5%** | `5.57 / 4.41 / 1.15 / 0.09 / 0.03 / 0.02` |
| **LSP `A_f = 6.8`** (`10×`) | 384 | 2.16 | 0.568 (`0.425` end) | 3.97 | 31.18 | `1375 / 1040 / 706` | `1584 / 1576` | 4.01 | 0.61 | 1.46 | **15.1%** | `25.2 / 29.3 / 10.6 / 0.76 / 0.28 / 0.22` |
| **LSP `A_f = 20.0`** (`30×`) | 417 | 4.43 | 0.530 (`0.357` end) | 3.71 | 31.02 | `1337 / 1015 / 697` | `1512 / 1511` | 6.49 | 1.13 | 2.63 | **17.4%** | `36.2 / 33.5 / 15.0 / 1.67 / 0.65 / 0.49` |

Worst end-of-window `FAST_CONSERVATION` residuals: `r272` (`C_rel = 1.18e-9`, `E_rel = 3.02e-10`), `A_f = 0.68` (`C_rel = 1.24e-9`, `E_rel = 6.21e-10`), `A_f = 6.8` (`C_rel = 2.42e-10`, `E_rel = 5.02e-10`), `A_f = 20.0` (`C_rel = 2.44e-10`, `E_rel = 7.30e-10`). The `r272` control is close to, not identical with, the archived `t6_y030_rad045_sa` row in [r273_t6_selfabs_summary.txt](data/fire_r273/r273_t6_selfabs_summary.txt) (`HRR = 31.48 vs 31.41 kW`, `inv(3.0 s) = 6.680 vs 6.664 mg`, `hot_vol = 3.96 vs 3.94 L`, `peakT = 1679 vs 1683 K`).

### What the coupled run shows

1. **Much less soot above the flame base than `r272`, without `soot_sheet_oxidation`.** Against the control, `A_f = 0.68` lowers the window-mean flux at $z = 1.0\text{ m}$ from `3.43` to `0.05 mg/s`, the in-flame hot-soot share rises (`10.9% → 58.1%`), and centreline $Y_{\text{soot}}(0.60\text{ m})$ falls from `1.43e-4` to `0.03e-4`. Most of the difference is already present at $z = 0.25\text{ m}$ (last-frame flux `0.33` against `7.51 mg/s`): far less soot survives the first quarter metre, not more burnout aloft.
2. **Monotone radiative cooling with stable heat release over the window.** Sweeping `A_f` from `0.68 → 6.8 → 20.0` cools the axis (`1655 → 1584 → 1512 K`, `-143 K`) and shrinks the `> 1300 K` volume (`4.27 → 3.97 → 3.71 L`), while HRR stays within `31.0–32.0 kW`. `0.65 s` is too short to rule out a later collapse.

### Review findings (2026-12-05): open before Phase 1b

1. **The tier-6 methane profile does not match NIST.** $Y_{\text{soot}}$ peaks at the burner face (`5.57e-4` at $0.02\text{ m}$, where NIST has about `1e-4`) and is `1.15e-4` at $0.14\text{ m}$ (NIST `8e-4`), `0.49e-4` at $0.20\text{ m}$ (NIST `5e-4`) and `0.09e-4` at $0.30\text{ m}$ (NIST `2e-4`): 7–20× low through most of the luminous zone. The near-zero value at $0.60\text{ m}$ agrees with NIST only because soot is gone three times too early. The offline tier-8 benchmark of §4 (peak `6.56e-4` at $0.20\text{ m}$) did not transfer to the coupled tier-6 run.
2. **Smoke-point breakthrough is not demonstrated.** `z1.0/peak` divides a window mean that includes the empty start-up frames by a peak. Over frames 7–9 the flux at $1.0\text{ m}$ is `0.14 / 1.48 / 2.66 mg/s` for `A_f = 0.68 / 6.8 / 20`, that is `0.20 / 0.22 / 0.13 mg/s` per unit prefactor: less than proportional, where breakthrough needs more than proportional. The ratio of flux at $1.0\text{ m}$ to flux at $0.25\text{ m}$ over the same frames (`39% / 68% / 54%`) is noisy and not monotone.
3. **Formation consumes oxygen at a kinetic rate with no mixing limit.** $\text{CH}_4 + \text{O}_2 \to \text{C} + 2\,\text{H}_2\text{O}$ releases about half the fuel's heating value. In a peak window cell ($1500\text{ K}$, $Y_{\mathrm{O}_2} = 0.02$, $\tau_{\text{mix}} = 0.04\text{ s}$, `dt = 1.6 ms`) formation uses `0.23×` the oxygen of primary combustion at `A_f = 0.68`, `2.3×` at `6.8` and `6.7×` at `20`. Above `A_f ≈ 3` it is the main heat-release path in those cells, and soot yield is set by how much oxygen leaks into rich cells, a grid artefact; oxygen-free rich gas forms none. This is why 3× the prefactor gave only `1.24×` the peak $Y_{\text{soot}}$ (`29 → 36e-4`): the prefactor stops distinguishing heavily sooting fuels. An oxygen-free vector in the same nullspace, $\text{CH}_4 + \text{CO}_2 \to 2\,\text{C} + 2\,\text{H}_2\text{O}$ (about $-15\text{ kJ/mol}$, capped by available $\text{CO}_2$), or a mixing-rate cap on formation, should be tested.
4. **Uncapped oxidation is strongly grid dependent.** Tier 6 (`dx = 4.08 cm`) runs about 200 K hotter on the axis at $z = 0.02\text{–}0.14\text{ m}$ (`1609–1655 K`) than tier 8 (`1226–1409 K`), which is a factor of about 7 in $k_{\text{LTB}}$ at the same oxygen level and moves the tier-6 peak down to the burner face.

Phase 1b should therefore, before any default is pinned:

- run a coupled **tier-8** window of at least 3–4 s for methane and one high `A_f`, reporting escape as flux divided by the integrated gross formation (already in the step budget);
- compare $\min(1/\tau_{\text{mix}}, k_{\text{LTB}})$ against uncapped oxidation in that coupled run, with $d_p$ of 15 and 25 nm;
- test the oxygen-free formation vector or a mixing-capped formation rate, logging formation's share of oxygen use and heat release;
- render a tier-8 frame set through the spectral path tracer;
- decide whether the default requires `soot_radiative_fraction_cap` (without it soot does not cool the flame and no radiative feedback exists), and how a fuel record with a non-zero soot yield selects this closure (today it is refused with a message that names `RISE_FIRE_METHANE_SOOT_YIELD`).

---

## 6. Verification & Unit Tests

- `FireSimulationSolverTest`: parser bounds, rich-window bounds (`Z <= 1.5 Z_st`, `Z >= 2.8 Z_st`, `T <= 1000 K`, `!primaryEligible`), Lee–Thring–Beér temperature monotonicity and `> 6×` (`1500 → 1300 K`) / `> 50×` (`1500 → 1100 K`) cooling quench, exact mass / `C,H,O,N` / `O2` / non-negative `CO2` / enthalpy / `ValidateFrozenMethaneSourcePacketLedger` closure under normal and `O2`-starved (`A_f = 500`) states, Binary32 grid pass with `soot_self_absorption=2`, and fail-closed mutual-exclusion guards; the shared oxygen limiter (an oxygen-short cell spends exactly its oxygen across primary, formation and oxidation), the shared fuel limiter (`A_f = 1000`, long step: exactly the cell's fuel reacts), temperature-ceiling bisection at a reduced extent (formed share preserved, ledger closes), and identical formation and oxidation with soot radiation off and in self-absorption modes 0, 1 and 2.
- `FireSolverTest` & `SimulationSceneSuiteTest`: `soot_lsp_prefactor` keyed-only-when-set (existing v4 cache keys unchanged), non-legacy-default behavior, range `(0, 1000]` validation, and refusal when combined with nonzero `methane_soot_yield`, `soot_sheet_oxidation`, or `inert_plume`, including when the yield or sheet oxidation comes from the legacy environment; an explicit zero yield is accepted, and the number `0.68` and the text `"0.68"` give the same key.
- Not covered: a pinned hash proving the unset path is bit-identical to the pre-change build (it is identical by construction: the legacy branch is the same arithmetic in the same order), and a CPU/Metal comparison with the option set (both backends use the one CPU source authority, so there is no separate Metal reaction kernel to diverge).

---

## 7. Primary Literature Citations

1. **Beji, T., Zhang, J., Yao, W., & Delichatsios, M. A. (2011).** A novel soot model for fires: Validation in a laminar non-premixed flame. *Combustion and Flame*, 158(2), 281–290.
2. **Chatterjee, P., de Ris, J. L., Wang, Y., & Dorofeev, S. B. (2011).** A model for soot radiation in buoyant diffusion flames. *Proceedings of the Combustion Institute*, 33(2), 2665–2671.
3. **Dalzell, W. H., & Sarofim, A. F. (1969).** Optical constants of soot and their application to heat-flux calculations. *Journal of Heat Transfer*, 91(1), 100–104.
4. **Falkenstein-Smith, R., Sung, K., Chen, J., & Hamins, A. (2022).** *The Structure of Medium-Scale Pool Fires.* NIST Technical Note 2082e2, DOI: `10.6028/NIST.TN.2082e2`; gas temperatures updated in Sung et al. (2024); global yields in **NIST TN 2162r1**, DOI: `10.6028/NIST.TN.2162r1`.
5. **Kent, J. H., & Wagner, H. Gg. (1984).** Why do diffusion flames emit smoke? *Combustion Science and Technology*, 41(5–6), 245–269.
6. **Köylü, Ü. Ö., & Faeth, G. M. (1992).** Structure of overfire soot in buoyant turbulent diffusion flames at long residence times. *Combustion and Flame*, 89(2), 140–156.
7. **Lautenberger, C. W., de Ris, J. L., Dembsey, N. A., Barnett, J. R., & Baum, H. R. (2005).** A simplified model for soot formation and oxidation in CFD simulation of non-premixed hydrocarbon flames. *Fire Safety Journal*, 40(2), 141–176.
8. **Lee, K. B., Thring, M. W., & Beér, J. M. (1962).** On the rate of combustion of soot in a laminar soot flame. *Combustion and Flame*, 6, 137–145.
9. **Markstein, G. H. (1984).** Relationship between smoke point and radiant emission from buoyant turbulent and laminar diffusion flames. *Symposium (International) on Combustion*, 20(1), 1055–1061.
10. **Tewarson, A. (2002).** Generation of Heat and Chemical Compounds in Fires. In *SFPE Handbook of Fire Protection Engineering* (3rd ed., Ch. 3-4).
11. **Xin, Y., & Gore, J. P. (2005).** Two-dimensional soot distributions in buoyant turbulent fires. *Proceedings of the Combustion Institute*, 30(1), 719–726, DOI: `10.1016/j.proci.2004.08.126`.
12. **Yao, W., Zhang, J., Nadjai, A., Beji, T., & Delichatsios, M. A. (2011).** A global soot model developed for fires: validation in laminar flames and application in turbulent pool fires. *Fire Safety Journal*, 46(7), 371–387.
