# Fire Soot Closure Analysis: LSP Rich-Window Formation & Lee–Thring–Beér Oxidation (Phase 1a → v5)

**Status:** **Promoted to `fire.methane` v5 default (2026-12-06).** Phase 1b (`feeb81ee3`) and Phase 1c empirical qualification (`3d9056261`, plus tier-8 floor-off confirmation `t8_m068_flooroff` below) cleared the empirical gate, and the v5 code/contract promotion is implemented: `fire.methane` version `"5"` defaults reacting methane to `soot_lsp_prefactor = "0.68"`, `soot_ltb_mixing_cap = "1"`, `soot_ltb_diameter_nm = "20"`, `soot_radiative_fraction_cap = "0.45"`, and `soot_self_absorption = 2` (`floor_emissivity` remains unset by default, as in v1–v4; directly verified at tier 8 in Table 5c-3 below), with `"off"` opt-out, automatic fallback for `inert_plume` and legacy `methane_soot_yield` / `soot_sheet_oxidation`, fail-closed radiative-coupling enforcement, `caseRecordId` (`lsp_o2free_ltb_v1` / `r273_soot_radiation_v1`) + `sourceInputIdentity_` lineage hashing, C++ fuel-record defaults/formation-heat guard, and re-pinned v5 scene keys. Caches from versions 1–4 remain playable. See §5c for tier-dependence caveats and the remaining tier-10 late-window note.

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

Diagnostic probes over 17 settled frames from the last 10 s of `r272_soot/tier8_y030/checkpoint_history` (`69×69×106`, `dx = 0.03059 m`, $Z_{st} = 0.05517$, evaluated with exact production `BuildOpenStageTransportEvaluations3D` and `ComputeMixingTimeS`) isolated the failure mechanism (note: the ad-hoc offline scripts behind §1 and §4 are not retained in the repo; coupled tier-8 verification is in §5b):

| Formation region under `r272` (`reacted * y_form`) | Share of total soot formed | Fate |
|---|---:|---|
| **Lean & cool** ($Z \le Z_{st},\; T \le 1300\text{ K}$) | **54.9%** | Formed on air side of burner rim ($z = 0.015\text{ m}, r = 0.09\text{–}0.12\text{ m}, T = 595\text{–}1144\text{ K}$); half swept radially inward ($u_r \approx -0.7\text{ m/s}$) into the axis at $z = 0.015\text{ m}$ (flattening the base), half lofted up the cool outer shear layer ($T < 1300\text{ K}$) without ever entering an oxidizing zone → **unburned smoke escape**. |
| **Lean & hot** ($Z \le Z_{st},\; T > 1300\text{ K}$) | **13.9%** | Formed outside the rich pyrolysis core (`68.8%` total formed in lean cells). |
| **Rich core** ($Z > Z_{st}$) | **31.2%** | Simultaneously oxidized inside the rich core ($z = 0.08\text{–}0.44\text{ m}, T = 1340\text{–}1558\text{ K}$) at full $1/\tau_{\text{mix}} \approx 26\text{ s}^{-1}$ because coarse-LES residual $Y_{\mathrm{O}_2} \approx 0.02 \gg s_C Y_{\text{soot}} \approx 0.0013$ gives $\theta = 1.0$, suppressing the in-flame peak. |

In NIST TN 2082e2 ([soot_nist37_species_source.csv](data/fire_r252/soot_nist37_species_source.csv)), measured $Y_{\text{soot}}$ starts low near the burner face ($Z \approx 4.4\,Z_{st}$ at $z = 1\text{ cm}$), climbs steeply across the rich window $Z \in [1.5, 3.0]\,Z_{st}$, peaks right as $Z \to 1.45\,Z_{st}$ ($z = 14\text{ cm}$), and oxidizes monotonically to zero as $Z$ falls below $Z_{st}$ ($z = 20\text{–}60\text{ cm}$).

---

## 2. Physical Model Equations (Phase 1b)

Implemented in [FireProductionSourceKernel.h](../src/Library/Utilities/FireProductionSourceKernel.h) (`EvaluateMethaneSootLspFormationRateKGPerM3S`, `EvaluateMethaneSootLtbOxidationRatePerS`, `BuildMethaneReactionPacket`, `BuildFrozenMethaneSourcePackets`) and wired to both CPU and Metal via `FireProductionCanonicalSourceAuthority` ([FireProductionSource.cpp](../src/Library/Utilities/FireProductionSource.cpp)) and `fire_simulation` option `soot_lsp_prefactor` ([FireSolver.cpp](../src/Library/Simulation/Fire/FireSolver.cpp), [FireParameterSchema.cpp](../src/Library/Simulation/Fire/FireParameterSchema.cpp)).

### 2.1 Rich-Window Laminar Smoke Point (LSP) Soot Formation with Smooth $C^1$ Turn-On

Adapted from Yao, Zhang, Nadjai, Beji & Delichatsios (2011), Beji et al. (2011), Lautenberger et al. (2005), and Chatterjee et al. (2011). The smoke-point scaling, $\rho^2 T^{2.25}\exp(-2000/T)$ dependence, and rich window scaled by $Z_{st}$ come from that family; the parabolic window $4u(1-u)$, the $T/1500\text{ K}$ normalization, the $C^1$ cubic Hermite ramp over $[1000\text{ K}, 1300\text{ K}]$, and the $\mathrm{O}_2$-free nullspace stoichiometry (§3) are RISE choices. Soot forms strictly inside ignited (`step.primaryEligible`), hot ($T > T_{\min} = 1000\text{ K}$), $\mathrm{CO}_2$-bearing, fuel-rich cells within a normalized mixture-fraction window scaled by $Z_{st}$:

$$Z_{st} = \frac{Y_{\mathrm{O}_2,\infty}}{Y_{\mathrm{O}_2,\infty} + s_{st}}, \qquad Z_{sf} = 1.5\,Z_{st}, \qquad Z_{so} = 2.8\,Z_{st}$$

$$f(Z) = \begin{cases} 4u(1-u), & u = \dfrac{Z - Z_{sf}}{Z_{so} - Z_{sf}} \in (0, 1) \\[6pt] 0, & \text{otherwise} \end{cases}$$

$$g(T) = \begin{cases} 0, & T \le 1000\text{ K} \\ t^2(3 - 2t), & t = \min\!\left(1,\;\dfrac{T - 1000\text{ K}}{300\text{ K}}\right),\; T > 1000\text{ K} \end{cases}$$

$$\dot{\omega}_{s,\text{form}} = A_f\,\rho_g^2\,f(Z)\,g(T)\left(\frac{T}{1500\text{ K}}\right)^{2.25}\exp\!\left(-\frac{2000\text{ K}}{T}\right) \qquad [\text{kg}/(\text{m}^3\cdot\text{s})]$$

- **$A_f \propto 1/L_{sp}$** is the single fuel-specific sooting prefactor ($\text{m}^3/(\text{kg}\cdot\text{s})$), inversely proportional to the fuel's laminar smoke point height $L_{sp}$ (Tewarson 2002; Markstein 1984; Delichatsios 1994). For methane, $A_f = 0.68\text{ m}^3/(\text{kg}\cdot\text{s})$ is a RISE calibration (methane has no directly measured laminar smoke point, and the $T/1500\text{ K}$ normalization makes $A_f$ non-comparable with unnormalized published prefactors).
- Because $[1.5\,Z_{st}, 2.8\,Z_{st}]$ is normalized by $Z_{st}$ (matching Yao et al. 2011's $1.58\,Z_{st} \le Z \le 2.5\text{–}3.0\,Z_{st}$), it transfers across methane ($Z_{st} = 0.0552$), propane ($Z_{st} = 0.0603$), heptane ($Z_{st} = 0.0622$), and wood volatiles ($Z_{st} \approx 0.14\text{–}0.19$) without per-fuel retuning of the window bounds.
- **Smooth $C^1$ turn-on (Phase 1b):** Replacing Phase 1a's hard $T > 1000\text{ K}$ cutoff (which had a ~21% fixed-$\rho_g$ / ~46% constant-pressure jump at $1000\text{ K}$) with $g(T)$ removes the discontinuity (`r(1001 K) < 1e-3 * r(1450 K)`) while leaving the settled tier-8 integrated formation rate unchanged (offline ratio `1.0000` across 17 settled tier-8 checkpoints).

### 2.2 Mixing-Capped Lee–Thring–Beér Surface Oxidation

Soot oxidation uses the kinetic surface rate of Lee, Thring & Beér (1962) with primary soot spherule diameter $d_p = 20\text{ nm}$ (Köylü & Faeth 1992; diagnostic override `RISE_FIRE_SOOT_LTB_DIAMETER_NM` in `[5, 100] nm`) and soot material density $\rho_s = 1800\text{ kg/m}^3$ (`SootEmissionDensityKGPerM3`):

$$P_{\mathrm{O}_2,\text{atm}} = \frac{q_{\mathrm{O}_2}\,R_u\,T}{M_{\mathrm{O}_2}\,P_{\text{atm}}}, \qquad R_u = 8314.46261815324\text{ J}/(\text{kmol}\cdot\text{K}), \qquad P_{\text{atm}} = 101{,}325\text{ Pa}$$

$$\dot{\omega}''_{\text{LTB}} = 1.085\times 10^5\,\frac{P_{\mathrm{O}_2,\text{atm}}}{\sqrt{T}}\exp\!\left(-\frac{19{,}780\text{ K}}{T}\right) \qquad [\text{kg}/(\text{m}^2\cdot\text{s})]$$

$$k_{\text{LTB}} = \frac{6}{\rho_s\,d_p}\,\dot{\omega}''_{\text{LTB}}, \qquad k_{\text{ox}} = \min\!\left(k_{\text{LTB}},\;\frac{1}{\tau_{\text{mix}}}\right) \qquad [\text{s}^{-1}]$$

$$m_{\text{ox}}^0 = \min\!\left(c_{\text{carbon}},\;\frac{q_{\mathrm{O}_2}}{s_C}\right)\left(1 - e^{-k_{\text{ox}}\,\Delta t}\right)$$

- **Why the $1/\tau_{\text{mix}}$ cap is the Phase 1b default** (`RISE_FIRE_SOOT_LTB_MIXING_CAP=1` when unset; `0` disables for A/B diagnostics):
  1. Uncapped $k_{\text{LTB}}$ evaluated on cell-mean $T$ and $Y_{\mathrm{O}_2}$ ignores sub-grid segregation between soot and $\mathrm{O}_2$ in coarse hot cells, creating a ~7× oxidation jump between tier 8 ($1409\text{ K} \to 6.5\text{ s}^{-1}$) and tier 6 ($1650\text{ K} \to 47\text{ s}^{-1}$ at $X_{\mathrm{O}_2} = 0.017$).
  2. With $\min(k_{\text{LTB}}, 1/\tau_{\text{mix}})$, hot coarse cells are physically bounded by turbulent micromixing ($1/\tau_{\text{mix}} \approx 25\text{ s}^{-1}$), preserving 1.5–1.9× more soot across the luminous zone (much closer to NIST, §5b), while cooler or radiatively cooled cells fall onto the exponential kinetic branch $k_{\text{LTB}} \ll 1/\tau_{\text{mix}}$ (dropping ~7.4× from $1500 \to 1300\text{ K}$ and $> 50\times$ by $1100\text{ K}$), driving Kent & Wagner (1984) smoke-point breakthrough cleanly.

---

## 3. Exact $\mathrm{O}_2$-Free Stoichiometry, Conservation & Shared Allocator (Phase 1b)

Because RISE's 7-species methane set `[\text{CH}_4, \text{O}_2, \text{N}_2, \text{CO}_2, \text{H}_2\text{O}, \text{CO}, \text{C(gr)}]` carries no $\text{H}_2$, decoupled soot formation must stay strictly inside the elemental nullspace of the species-element matrix $E$ (`C, H, O, N`).

In Phase 1a, formation used the $\mathrm{CO}_2$-cancelling partial-oxidation vector $\text{CH}_4 + \text{O}_2 \to \text{C(gr)} + 2\,\text{H}_2\text{O}$. Review showed that this consumed $\mathrm{O}_2$ at a kinetic rate with no $1/\tau_{\text{mix}}$ cap (releasing $+34.04\text{ MJ/kg C}$, overtaking primary combustion above $A_f \approx 3$, forming zero soot in truly $\mathrm{O}_2$-free rich gas, and saturating on leaked $\mathrm{O}_2$).

**Phase 1b replaces it with the $\mathrm{O}_2$-free nullspace vector** (suggested in the Phase 1a review):

Let $\boldsymbol{\nu}_{\text{prim}}$ be `fuel.PrimaryReactionDelta()`, $\boldsymbol{\nu}_{\text{ox}}$ be `fuel.SootOxidationDelta()`, and define the exact fuel-per-carbon ratio that cancels $\mathrm{O}_2$ identically:

$$r_F = \frac{s_C}{s_{st}} \qquad \left(= \frac{2.66421}{3.98929} = 0.667840\text{ kg CH}_4/\text{kg C}\right)$$

$$\boldsymbol{\nu}_{\text{form}} = r_F\,\boldsymbol{\nu}_{\text{prim}} - \boldsymbol{\nu}_{\text{ox}}$$

- **Zero $\mathrm{O}_2$ consumed** ($\nu_{\text{form,O}_2} = r_F(-s_{st}) - (-s_C) \equiv 0$ identically). Soot forms even in genuinely $\mathrm{O}_2$-free rich cores and never steals $\mathrm{O}_2$ from primary combustion.
- **Nearly thermoneutral:** For $\text{CH}_4$:
  $$\text{CH}_4 + \text{CO}_2 \longrightarrow 2\,\text{C(gr)} + 2\,\text{H}_2\text{O}$$
  Consumes $s_{\text{form,CO}_2} = s_{\text{ox,CO}_2} - r_F\,\nu_{\text{prim,CO}_2} = 1.83210\text{ kg CO}_2/\text{kg C}$, with reaction heat $r_F\,\text{LHV} - \Delta h_C = +0.647\text{ MJ/kg C}$ ($-15.28\text{ kJ/mol CH}_4$ — **53× smaller** than Phase 1a's partial oxidation, so formation never acts as a kinetic heat-release channel).
- **Generalizes cleanly to future fuels:** $\text{C}_3\text{H}_8 + 2\,\text{CO}_2 \to 5\,\text{C(gr)} + 4\,\text{H}_2\text{O}$ and wood volatiles $\text{C}_x\text{H}_y\text{O}_z$ in the same formula $r_F = s_C/s_{st}$.
- **Abundant $\mathrm{CO}_2$ headroom (offline check):** Checked offline across 17 settled soot-free tier-8 checkpoints (`r270_floor_radiation/tier8_eps1`), rate-weighted rich-window $Y_{\mathrm{CO}_2} = 0.1183$ vs $Y_{\mathrm{O}_2} = 0.0346$ (**3.42× more mass, ~5× more stoichiometric headroom**), with `0.0000%` $\mathrm{CO}_2$-clipped and $\mathrm{CH}_4$-clipped formation at $A_f = 0.68, 3.4, 6.8, 20.0$. (Per-cell clipping was not separately logged during the coupled tier-8 runs.)

### Shared Fuel & Oxygen Allocator

Given individually bounded candidates $m_{\text{prim}}^0$, $m_{\text{form}}^0 \le \min(\dot{\omega}_{s,\text{form}}\Delta t,\, q_F/r_F,\, q_{\mathrm{CO}_2}/s_{\text{form,CO}_2})$, and $m_{\text{ox}}^0$:

$$D_F = m_{\text{prim}}^0 + r_F\,m_{\text{form}}^0, \qquad \theta_F = \min\!\left(1,\;\frac{q_F}{D_F}\right)$$

$$D_O = s_{st}\,(\theta_F m_{\text{prim}}^0) + s_C\,m_{\text{ox}}^0, \qquad \theta_O = \min\!\left(1,\;\frac{q_{\mathrm{O}_2}}{D_O}\right)$$

$$m_{\text{prim}} = \theta_O\theta_F m_{\text{prim}}^0, \qquad m_{\text{form}} = \theta_F m_{\text{form}}^0, \qquad m_{\text{ox}} = \theta_O m_{\text{ox}}^0, \qquad m_{\text{reacted}} = m_{\text{prim}} + r_F\,m_{\text{form}}$$

Writing `packet.reactedFuelKGPerM3 = m_reacted`, `packet.grossCarbonFormedKGPerM3 = m_form`, `packet.oxidizedCarbonKGPerM3 = m_ox`, with `netOxidized = m_ox - m_form`, satisfies **every existing conservation identity** in `ValidateFrozenMethaneSourcePacketLedger`, `CertifiedBinary32SourcePacket`, and `FireProductionCanonicalSourceAuthority` (shared by both CPU and Metal) to machine precision with zero changes to the ledger or Metal kernels.

---

## 4. Offline 3D Passive-Tracer Benchmark (Historical Phase 1a Pre-Screening)

Prior to coupled testing, a steady 3D passive-tracer benchmark on 17 settled tier-8 frames (`r272_soot/tier8_y030`, ad-hoc scratch tool not retained in the repo) compared `r272` (`40.7%` escape, $\chi^2/N = 18.81$) against Yao-LSP + $\min(1/\tau_{\text{mix}}, k_{\text{LTB}})$ (`15.3%` clean → `58.5%` cooled, $\chi^2/N = 8.26$) and uncapped $k_{\text{LTB}}$ (`3.8%` → `58.5%`, $\chi^2/N = 6.52$). As the Phase 1a review noted, passive-tracer results do not capture radiative coupling or grid-dependent temperature shifts, so the authoritative comparison is the coupled tier-8 matrix in §5b below.

---

## 5. Coupled Verification

### 5a. Phase 1a Tier-6 A/B (Historical, Superseded by §5b)

Phase 1a ran four `0.65 s` coupled tier-6 Metal arms (`dx = 4.08 cm`, `cap = 0.45`, `sa = 2`, partial-oxidation formation, uncapped $k_{\text{LTB}}$; retained under `r273_poor_burn/lsp_phase1a/`). That run confirmed zero retries and exact packet conservation, but review identified four P1 issues: (1) tier-6 $Y_{\text{soot}}$ peaked at the burner face (`5.57e-4`) and fell 7–20× below NIST over $0.14\text{–}0.30\text{ m}$; (2) `0.65 s` (< 2 puff cycles from zero soot) was still filling and showed sub-linear flux per unit $A_f$; (3) $\mathrm{O}_2$-consuming formation overtook primary combustion above $A_f \approx 3$ and saturated on leaked $\mathrm{O}_2$; and (4) uncapped $k_{\text{LTB}}$ had ~7× tier-6 vs tier-8 grid sensitivity.

### 5b. Phase 1b Settled Tier-8 Coupled A/B Matrix (Metal + Six-Flux Soot Self-Absorption)

Six coupled 3D **tier-8** Metal arms (`69×69×106`, `dx = 0.030593 m`, `RISE_FIRE_FLOOR_EMISSIVITY=1`, `RISE_FIRE_SOOT_RADIATIVE_FRACTION_CAP=0.45`, `RISE_FIRE_SOOT_SELF_ABSORPTION=2`, `RISE_FIRE_FAST_MODE=1`, `RISE_FIRE_WORKERS=12`, `RISE_FIRE_SOURCE_STEP_CAP_S=inf`, natural CFL `dt ≈ 2.3 ms`) were run from the settled zero-soot `r270_floor_radiation/tier8_eps1` step-9033 state (`t = 14.6716 s`, re-canonicalized to strict v4 with `max |ΔT| = 1.36e-12 K`; artifacts retained outside git under `r273_poor_burn/lsp_phase1b/` in the fire calibration archive). Note on timestep/fast-mode provenance: a short `0.08 s` (`35–49` step) floor-off probe (`case ID 67cc…`, vs `1029…` for the floor-on arms) showed `0.32% / 0.65% / 0.08%` agreement in formation / oxidation / $\chi_{\text{rad}}$ between `dt = 1.646 ms` and natural CFL, but the exact floor-on fast-mode uncapped configuration has **not** yet been verified against a certified non-fast-mode `1.646 ms` run (which remains required before v5 default, especially given `r275`'s open fast-mode puffing-frequency note):

- Four `3.0 s` runs (~9 puff cycles, `48` VDB frames at `16 Hz` anchored to `10.46604 s`), analyzed over the `[1.04 s, 2.98 s]` tail (`32` frames, `dt = 1.938 s`, excluding the first `1.0 s` fill transient) joined with the per-step integrated formation/oxidation/HRR/radiation budget (`soot_budget.tsv`).
- Two `1.5 s` $d_p$ sensitivity arms (`15 nm` and `25 nm`) branched from the `step_500` snapshot (`t = 15.698 s`) of `t8_m068_mixcap`, compared over the matched `[16.216 s, 17.154 s]` window (`16` frames, `0.5–1.5 s` after branching; short-window lower bound on sensitivity).

All six arms completed with zero retries, zero flame collapse over `3.0 s`, and `FAST_CONSERVATION` residuals `~10⁻¹⁰` (`tolerance = 1.0e-5`). Every arm closes its integrated soot mass balance (`net_unox = gross_formed − oxidized` vs vertical `flux(1.0 m)` and `flux(1.5 m)`) to within **1–5%**:

#### Table 5b-1: Tier-8 Main Matrix (`[1.04 s, 2.98 s]`, `32` frames, `cap = 0.45`, `sa = 2`)

| Arm (`d_p = 20 nm`) | Wall (min) | Gross formed (mg/s) | Oxidized (mg/s, %) | Net unox (mg/s) | **`flux(1.0 m)` (mg/s)** | **`flux(1.0 m)` / formed** | Smoke yield `flux / fuel` | `HRR` (kW) | **`chi_rad`** | Soot HRR share | `Tc(0.1/0.3/0.6 m)` (K)† | `mean_inv` (mg) | `flux(1.0 m)` 1st vs 2nd half (mg/s) |
|---|---:|---:|---|---:|---:|---:|---:|---:|---:|---:|---|---:|---|
| **`t8_m068_mixcap`** ($A_f = 0.68$, $\min(k, 1/\tau)$) | 37.4 | 7.620 | 6.715 (`88.1%`) | 0.905 | **0.894** | **11.73%** | `0.14%` | 32.82 | **0.2124** | 0.67% | `1565 / 1383 / 974` | 1.598 | `0.907 vs 0.881` |
| **`t8_m068_uncap`** ($A_f = 0.68$, uncapped $k_{\text{LTB}}$) | 36.2 | 7.691 | 7.384 (`96.0%`) | 0.307 | **0.321** | **4.17%** | `0.05%` | 32.84 | **0.2072** | 0.74% | `1572 / 1389 / 982` | 0.659 | `0.322 vs 0.321` |
| **`t8_m680_mixcap`** ($A_f = 6.8$, `10×`, $\min(k, 1/\tau)$) | 34.6 | 40.199 | 33.587 (`83.6%`) | 6.612 | **6.378** | **15.87%** | `0.98%` | 32.48 | **0.2645** | 3.39% | `1401 / 1308 / 937` | 11.267 | `6.079 vs 6.678` |
| **`t8_m2000_mixcap`** ($A_f = 20.0$, `29×`, $\min(k, 1/\tau)$) | 33.4 | 69.207 | 46.955 (`67.8%`) | 22.253 | **21.173** | **30.59%** | `3.26%` | 32.00 | **0.3080** | 4.81% | `1283 / 1181 / 867` | 35.485 | `19.978 vs 22.368` |

*(Settled `flux(1.50 m)` = `0.877 / 0.307 / 6.380 / 21.028 mg/s`. Fuel feed rate = `650 mg/s`. †`Tc` uses the `ab_frames` nearest-layer `int(h/dx)` 3×3 axis mean; linearly interpolated `T(0.30 m)` is `1367 / 1372 / 1297 / 1168 K`.)*

#### Table 5b-2: Centerline $Y_{\text{soot}}$ ($\times 10^{-4}$, 3×3 axis mean) vs NIST TN 2082e2

Physical $z$ is the primary comparison (Heskestad gives RISE a taller flame, $0.64\text{ m}$ vs NIST's $0.59\text{ m}$, despite RISE's smaller $0.30\text{ m}$ vs $0.37\text{ m}$ burner); $z/D$-scaled heights ($z_{\text{RISE}} = z_{\text{NIST}} \times 0.30/0.37$) are included for reference only:

| Arm / Dataset | Scale | `0.02 m` | `0.06 m` | `0.14 m` | `0.20 m` | `0.30 m` | `0.45 m` | `0.60 m` | `0.75 m` |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|
| **NIST TN 2082e2 ([CSV](data/fire_r252/soot_nist37_species_source.csv))** | physical $z$ | `2.0` (`1.0` at `1 cm`) | `5.0` | **`8.0`** | **`5.0`** | **`2.0`** | `1.0` | `0.0` | `0.0` |
| Phase 1a tier-6 (`A_f = 0.68`, uncapped) | physical $z$ | `5.57` | `4.41` | `1.15` | `0.49` | `0.09` | — | `0.03` | `0.02` |
| **`t8_m068_mixcap`** ($A_f = 0.68$, $\min(k, 1/\tau)$) | **physical $z$** | `4.45` | **`4.75`** | **`3.57`** | **`2.33`** | **`1.14`** | **`0.45`** | `0.24` | `0.16` |
| `t8_m068_mixcap` ($A_f = 0.68$, $\min(k, 1/\tau)$) | $z/D$ ref | `4.40` | `4.78` | `4.13` | `3.08` | `1.70` | `0.74` | `0.38` | `0.24` |
| `t8_m068_uncap` ($A_f = 0.68$, uncapped) | physical $z$ | `3.60` | `3.56` | `2.26` | `1.38` | `0.49` | `0.14` | `0.08` | `0.05` |
| `t8_m680_mixcap` ($A_f = 6.8$, `10×`) | physical $z$ | `36.69` | `33.92` | `19.36` | `12.33` | `6.16` | `2.87` | `1.71` | `1.22` |
| `t8_m2000_mixcap` ($A_f = 20.0$, `29×`) | physical $z$ | `88.51` | `73.93` | `39.32` | `26.65` | `16.42` | `9.69` | `6.60` | `4.54` |

#### Table 5b-3: Primary Spherule Diameter $d_p$ Sensitivity (`A_f = 0.68`, `mixcap = 1`, matched `[16.216 s, 17.154 s]`, `16` frames, `0.5–1.5 s` after branch)

| $d_p$ (nm) | Gross formed (mg/s) | Oxidized (mg/s) | `flux(1.0 m)` (mg/s) | `flux(1.0 m)` / formed | `mean_inv` (mg) | `chi_rad` | $Y_{\text{soot}}$ (physical $z$, $\times 10^{-4}$) at `0.14 / 0.20 / 0.30 m` |
|---:|---:|---:|---:|---:|---:|---:|---|
| **15** | 7.412 | 6.530 | 0.847 | `11.43%` | 1.559 | `0.2114` | `3.32 / 2.25 / 1.10` |
| **20** (default) | 7.381 | 6.415 | 0.915 | `12.40%` | 1.641 | `0.2118` | `3.44 / 2.33 / 1.15` |
| **25** | 7.344 | 6.294 | 0.994 | `13.53%` | 1.734 | `0.2123` | `3.60 / 2.45 / 1.22` |

### Assessment Against the Four Phase 1a Review Findings

1. **$\mathrm{O}_2$ theft and kinetic heat release (P1 #1 — closed):** $\text{CH}_4 + \text{CO}_2 \to 2\,\text{C} + 2\,\text{H}_2\text{O}$ consumes zero $\mathrm{O}_2$ by construction (covered by unit test), releases 53× less heat (`0.647 MJ/kg C`), works in $\mathrm{O}_2$-free rich cores, and distinguishes methane (`0.14%` smoke yield), moderate sooty (`0.98%`), and heavy sooty (`3.26%`) fuels via radiative cooling rather than leaked-$\mathrm{O}_2$ saturation.
2. **Grid sensitivity of oxidation (P1 #2 — measured across tiers 6/8/10 in §5c):** On tier 8, `mixcap = 1` (`min(k_LTB, 1/tau_mix)`) changes escaping flux by `2.8×` vs uncapped (`0.894` vs `0.321 mg/s`), retains `1.5–1.9×` more luminous-zone soot, and shows `±8%` escaping-flux sensitivity over `d_p = 15–25 nm` in the `0.5–1.5 s` post-branch window (a short-window lower bound). Cross-tier runs at tiers 6, 8, and 10 are reported in §5c (formation and $\chi_{\text{rad}}$ converge between tiers 8 and 10, while escaping smoke and upper-flame $Y_{\text{soot}}$ remain tier-dependent).
3. **NIST methane centerline profile (P1 #3 — substantially improved, model-form limits remain):** Verified directly against [soot_nist37_species_source.csv](data/fire_r252/soot_nist37_species_source.csv) (byte-identical to the MaCFP data file; TN 2082e2 itself only plots methane soot in Fig. 12 / Fig. H.7, and the CSV is rounded to `1e-4`, so `2.0` at `0.30 m` spans `1.5–2.5`). Over `0.14–0.30 m` in physical $z$, `t8_m068_mixcap` closes the Phase 1a tier-6 deficit from `7–20×` down to **`1.75–2.2×`** (`3.57 / 2.33 / 1.14` vs NIST `8.0 / 5.0 / 2.0 × 10⁻⁴`, and `3.48 / 2.78 / 1.65` at tier 10, §5c). Remaining known limits: the `2.3×` deficit at NIST's `0.14 m` peak does not close with grid refinement (`3.57 → 3.48`, a model-form limit), the profile is flat over the bottom three cells (`2.2×` NIST `2.0e-4` at `0.02 m` on tier 8, `1.9×` on tier 10), and the peak sits near `0.05–0.06 m` rather than `0.14 m`.
4. **Radiative smoke-point breakthrough (P1 #4 — demonstrated in escape fraction, extended to `5.5 s` in §5c):** True escaping fraction `flux(1.0 m) / gross_formed` jumps monotonically from **`11.73% → 15.87% → 30.59%`** (`2.61×`, stable from the first `0.5 s` in each arm) as `chi_rad` climbs `0.212 → 0.265 → 0.308` and `Tc(0.3 m)` cools `1383 → 1308 → 1181 K`, with `HRR` holding at `32.82 → 32.48 → 32.00 kW`. Nuances: escaping flux per unit $A_f$ is `1.31 → 0.94 → 1.06 mg/s`, so the full `0.68 → 20` sweep is slightly sub-linear in $A_f$ (`23.7×` flux for `29.4×` $A_f$) while the `6.8 → 20` step is faster than $A_f$ (`3.32×` vs `2.94×`, and `1.93×` faster than gross-formation growth `1.72×`). At `A_f = 20`, `Tc(0.1 m) ≈ 1280 K` sits inside the `[1000, 1300 K]` formation ramp, so the ramp bounds shape that regime; `5.5 s` stability runs confirming flat escaping flux and zero collapse are reported in §5c.
5. **Spectral path-tracer visual check** (`pathtracing_spectral_rasterizer`, HWSS + OIDN, `16` samples, preview fidelity, `--width 320 --height 480` override on `r273_sooty_showcase.RISEscene.in`, settled frame `110` at `t = 17.34 s`, flame ~`35×90 px`):
   - `A_f = 0.68`: bright yellow-white incandescent flame with a faint bluish base fringe and no visible smoke against the gray wall.
   - `A_f = 6.8`: slightly deeper yellow-orange flame with a barely visible smoke wisp above the tip.
   - `A_f = 20.0`: noticeably cooler orange-red flame topped by a translucent gray smoke column rising the full `3.2 m` domain height.

### 5c. Phase 1c Qualification Matrix (Cross-Tier 6/8/10 Sensitivity, 5.5 s Stability, and Certified Non-Fast-Mode)

Seven reported qualification arms (each with retained `.log`, `soot_budget.tsv`, VDB frames, and `workers` / `source_step_cap_s` / `fast_mode` / `floor_emissivity` recorded in `result.txt`; zero retries across the seven reported runs; artifacts retained outside git under `r273_poor_burn/lsp_phase1c/`) address the empirical prerequisites from the Phase 1b review.

**Flux measurement method note:** Vertical soot fluxes in Tables 5b-1 through 5c-3 evaluate $\sum_{x,y} c(x,y,z)\,w(x+1,y+1,z+1)\,\Delta x^2$ (matching `tools/fire/r272/soot_flux.cpp`'s `+1` index offset for the frame's cell-registered `velocity` grid). Using an un-offset `c(x,y,z) * w(x,y,z)` product reads 6–16% low depending on tier; an independent control-volume balance (integrated `net_unox` minus inventory change below the plane) agrees with the `+1`-offset fluxes to within 1.5% on every arm.

#### Table 5c-1: Cross-Tier Grid Sensitivity (Tiers 6, 8, and 10; `A_f = 0.68`, `d_p = 20 nm`, `cap = 0.45`, `sa = 2`, `floor = 1`, `3.0 s` runs, settled tail `[1.03–1.06 s, 2.96–3.00 s]`, `32` frames)

| Arm (`dx`) | `mixcap` | `dt_cap` | Wall (min) | Gross formed (mg/s) | Oxidized (mg/s, %) | **`flux(1.0 m)` (mg/s)** | **`flux(1.0 m)` / formed** | `HRR` (kW) | `chi_rad` | `hot_L` (`>1300 K`, L) | $Y_{\text{soot}}$ (phys $z$, $\times 10^{-4}$) at `0.02 / 0.06 / 0.14 / 0.20 / 0.30 / 0.45 m` |
|---|---:|---|---:|---:|---|---:|---:|---:|---:|---:|---|
| `t6_m068_mixcap` (`4.08 cm`) | 1 | `inf` | 11.8 | 4.651 | 3.964 (`85.2%`) | 0.686 | `14.75%` | 32.68 | 0.2067 | 4.31 | `3.45 / 2.76 / 1.23 / 0.69 / 0.31 / 0.17` |
| `t6_m068_uncap` (`4.08 cm`) | 0 | `inf` | 12.4 | 4.783 | 4.568 (`95.5%`) | 0.221 | `4.62%` | 32.67 | 0.2033 | 4.35 | `2.65 / 1.95 / 0.62 / 0.26 / 0.08 / 0.04` |
| `t8_m068_mixcap` (`3.06 cm`) | 1 | `inf` | 37.4 | 7.620 | 6.715 (`88.1%`) | 0.894 | `11.73%` | 32.82 | 0.2124 | 5.34 | `4.45 / 4.75 / 3.57 / 2.33 / 1.14 / 0.45` |
| **`t10_m068_mixcap`** (`2.45 cm`) | 1 | `1.646 ms` | 91.1 | **8.192** | 7.451 (`91.0%`) | **0.731** | **`8.92%`** | **33.03** | **0.2141** | 6.19 | **`3.84 / 4.26 / 3.48 / 2.78 / 1.65 / 0.61`** |
| **NIST TN 2082e2 reference**† | — | — | — | — | `>95%` | `<0.65` | low | 34.5 | 0.20 | — | `2.0 / 5.0 / 8.0 / 5.0 / 2.0 / 1.0` |

*(†In the NIST row, only the centerline $Y_{\text{soot}}$ profile comes from [soot_nist37_species_source.csv](data/fire_r252/soot_nist37_species_source.csv) [MaCFP data release, rounded to `1e-4`; TN 2082e2 only plots methane soot]; the global burnout / `chi_rad` / `34.5 kW` reference values come from NIST TN 2082e2 / TN 2162r1 text.)*

**Cross-tier caveats and findings:**
- **Formation converges between tiers 8 and 10; escaping smoke and upper-flame profile do not:** Tier 8 → 10 gives `gross_formed` `+7.5%`, `chi_rad` `+0.0017`, and `Y_soot(0.14 m)` `-2.5%`, whereas `flux(1.0 m)` drops `-18%` (`0.894 → 0.731 mg/s`), `Y_soot` at `0.20 / 0.30 / 0.45 m` rises `+19% / +45% / +36%`, escaping fraction falls ~`3 pp` per tier (`14.75% → 11.73% → 8.92%`) without levelling, and the underlying flame's `> 1300 K` volume continues growing (`4.31 → 5.34 → 6.19 L`).
- **Peak deficit is a model-form limit:** At NIST's peak (`0.14 m`) and `0.06 m`, `Y_soot` moves slightly *down* from tier 8 to tier 10 (`3.57 → 3.48` vs `8.0`, `4.75 → 4.26` vs `5.0`), showing the `2.3×` peak deficit does not respond to grid refinement; only the `0.02 m` base (`4.45 → 3.84` vs `2.0`) and upper-flame `0.20–0.45 m` stations move toward NIST.
- **Tier 6 differs visibly from tier 8:** Tier 6 forms 39% less soot (`4.65` vs `7.62 mg/s`) and carries `2.9–3.7×` less luminous-zone soot than tier 8 (`mixcap = 1` reduces tier-6/tier-8 luminous-zone spread vs uncapped `3.7–6.1×`, but a v5 default of `A_f = 0.68` will still give visibly tier-dependent smoke/luminance; this must be stated in the v5 contract).
- **Tier-10 start-state provenance & two failed pre-`r264` probes:** Two initial tier-10 probes (`probe_t10_cap`, `probe_t10_fast`) starting from the older `r237_tier10_full_window.v1` step-6489 checkpoint (`t = 10.47 s`, pre-`r264` numerics; ran at ~84 kW, `chi_rad = 0.048`) failed after 7–8 steps with `projected-Heun resident stage device validation failed` and a production rejection. The reported `t10_m068_mixcap` arm instead resumed from `r262_combined/onset_tier10/final.checkpoint` (`t = 3.0 s`, so its `4.06–6.0 s` tail sits ~`2.2 s` after pilot-off, similar to tier 6's `3.4–5.4 s` window, whereas tier 8 samples `15.7–17.7 s`; no thermal transient appeared in HRR, `chi_rad`, `hot_L`, or `Tc` from the first `0.5 s`, and one stray budget row at `3.06358 s` lies outside the tail). Tier 10 also used the `1.646 ms` step cap while tiers 6 and 8 ran uncapped (bounded to `≤ 3%` by Table 5c-3).

#### Table 5c-2: Long-Window `5.5 s` High-$A_f$ Stability (~16 Puff Cycles, Tier 8, `[2.54 s, 5.48 s]` tail, `48` frames)

| Arm (`mixcap = 1, d_p = 20 nm`) | Wall (min) | Gross formed (mg/s) | Oxidized (mg/s, %) | Net unox (mg/s) | `flux(1.0 / 1.5 m)` (mg/s) | **`flux(1.0 m)` / formed** | `flux(1.0 m)` 1st vs 2nd half (mg/s) | `HRR` (kW) | `chi_rad` | `hot_L` (L) | `Tc(0.1/0.3/0.6 m)` (K) |
|---|---:|---:|---|---:|---|---:|---|---:|---:|---:|---|
| **`t8_m680_5s`** ($A_f = 6.8$) | 61.1 | 40.400 | 33.763 (`83.6%`) | 6.637 | `6.732 / 6.615` | **`16.66%`** | `6.776 vs 6.688` (`-1.3%`) | 32.63 | 0.2650 | 4.43 | `1421 / 1299 / 958` |
| **`t8_m2000_5s`** ($A_f = 20.0$) | 57.8 | 69.540 | 47.029 (`67.6%`) | 22.511 | `22.400 / 22.491` | **`32.21%`** | `22.186 vs 22.615` (`+1.9%`) | 32.01 | 0.3086 | 2.72 | `1297 / 1177 / 861` |

Both high-$A_f$ arms show stationary escaping flux over `[2.54 s, 5.48 s]` (`-1.3%` and `+1.9%` half-to-half), close mass balance (`net_unox` vs `flux(1.5 m)`) to `< 0.2 pp`, and show zero late radiative collapse in `HRR`, `hot_L`, or `Tc` over `5.5 s`. Note that at `A_f = 20`, `chi_rad` (`0.3056 → 0.3131`), formation (`68.6 → 73.1 mg/s`), and inventory (`40.6 → 43.1 mg`) still show mild quarter-to-quarter creep (~`2×` the `A_f = 6.8` quarter noise).

#### Table 5c-3: Certified Non-Fast-Mode Tier-8 Confirmations (`fast_mode` unset, `dt_cap = 1.646 ms`, `floor = 1`, `[1.04 s, 2.98 s]`, `32` frames)

| Arm (`mixcap = 1, d_p = 20 nm`) | Mode / `dt_cap` | Wall (min) | Gross formed (mg/s) | Oxidized (mg/s, %) | `flux(1.0 m)` (mg/s) | **`flux(1.0 m)` / formed** | `HRR` (kW) | `chi_rad` | `hot_L` (L) | $Y_{\text{soot}}$ (phys $z$, $\times 10^{-4}$) at `0.02 / 0.06 / 0.14 / 0.20 / 0.30 m` |
|---|---|---:|---:|---|---:|---:|---:|---:|---:|---|
| `t8_m068_mixcap` ($A_f = 0.68$, `floor_emissivity=1`) | fast / `inf` | 37.4 | 7.620 | 6.715 (`88.1%`) | 0.894 | `11.73%` | 32.82 | 0.2124 | 5.34 | `4.45 / 4.75 / 3.57 / 2.33 / 1.14` |
| **`t8_m068_flooroff`** ($A_f = 0.68$, **`floor_emissivity` unset — shipped v5 default**) | fast / `inf` | 38.6 | **7.104** (`-6.8%`) | **6.214** (`87.5%`) | **0.889** (`-0.6%`) | **`12.51%`** (`+0.78 pp`) | **32.88** | **0.2113** | **5.12** | **`4.41 / 4.74 / 3.30 / 2.32 / 1.08`** |
| **`t8_m068_cert`** ($A_f = 0.68$, `floor_emissivity=1`) | **certified / `1.646 ms`** | 97.4 | **7.505** (`-1.5%`) | **6.602** (`88.0%`) | **0.877** (`-1.9%`) | **`11.69%`** (`-0.04 pp`) | **32.67** | **0.2125** | **5.33** | **`4.44 / 4.68 / 3.56 / 2.47 / 1.15`** |
| `t8_m2000_mixcap` ($A_f = 20.0$, `floor_emissivity=1`) | fast / `inf` | 33.4 | 69.207 | 46.955 (`67.8%`) | 21.173 | `30.59%` | 32.00 | 0.3080 | 2.75 | `88.51 / 73.93 / 39.32 / 26.65 / 16.42` |
| **`t8_m2000_cert`** ($A_f = 20.0$, `floor_emissivity=1`) | **certified / `1.646 ms`** | 95.7 | **71.226** (`+2.9%`) | **49.168** (`69.0%`) | **21.037** (`-0.6%`) | **`29.54%`** (`-1.05 pp`) | **31.98** | **0.3107** | **2.77** | **`89.39 / 75.02 / 40.63 / 26.85 / 17.02`** |

Certified non-fast-mode runs (confirmed by `fast_mode unset`, absence of the fast-mode banner, all 1824 accepted steps at `dt = 0.0016462659696117043`, and zero rejections; logs do not print explicit per-step seal lines) reproduce the fast-mode uncapped-CFL results within `0.04–1.05 pp` in escaping fraction, `0.0001–0.0027` in `chi_rad`, `0.06–0.5%` in `HRR`, `0.6–1.9%` in escaping flux, and `1–6%` in centerline $Y_{\text{soot}}(z)$ (`+6%` at `0.20 m` for `A_f = 0.68`). The like-for-like floor-off run `t8_m068_flooroff` (exact shipped v5 default: `floor_emissivity` unset, `case_record_id = 7a447513…f1a1`, zero retries) matches `t8_m068_mixcap` within `-0.6%` in escaping flux (`0.889` vs `0.894 mg/s`), `-0.0011` in `chi_rad` (`0.2113` vs `0.2124`), `+0.2%` in `HRR`, `-6.8%` in gross formed (`7.104` vs `7.620 mg/s`), `+0.78 pp` in escape fraction (`12.51%` vs `11.73%`), and `0–8%` across centerline $Y_{\text{soot}}(z)$.

### `fire.methane` v5 Code / Contract Promotion (Implemented 2026-12-06)

Code and contract items implemented for v5:

1. **Lineage & cache/checkpoint isolation (`FireCase`, `FireRunFrames`, `FireProductionSource`):** Active v5 soot closure parameters (`soot_lsp_prefactor`, `soot_ltb_mixing_cap`, `soot_ltb_diameter_nm`, `soot_radiative_fraction_cap`, `soot_self_absorption`) are hashed into `FireCase::caseRecordId` (optional `soot_closure` CBOR block, `model_version` = `lsp_o2free_ltb_v1` or `r273_soot_radiation_v1`) and `sourceInputIdentity_` so checkpoints cannot silently cross active LSP / radiative-cap / self-absorption closures. Legacy `methane_soot_yield` and `soot_sheet_oxidation` remain keyed at the solver/scene cache level but are not hashed into `FireCase::caseRecordId` or `sourceInputIdentity_`. Historical unauthored cases (`hasSootClosure == false`) keep bit-identical `r57` case IDs and low-level driver defaults.
2. **Radiative-coupling policy & solver defaults (`FireSequence.h`, `FireSolver`, `FireParameterSchema`):** `FireMethaneSolverVersion` bumped `"4" → "5"` (versions `"1".."5"` playable). Reacting methane defaults to `soot_lsp_prefactor = "0.68"`, `soot_ltb_mixing_cap = "1"`, `soot_ltb_diameter_nm = "20"`, `soot_radiative_fraction_cap = "0.45"`, `soot_self_absorption = 2` (`floor_emissivity` remains unset by default, as in v1–v4) via shared `ResolveFireSootDefaults()` (so `FireSolver::Configure` and `FireParameterSchema::Complete` always produce identical maps and keys, including explicit defaults, fallback paths, and empty text). Active `soot_lsp_prefactor` refuses `soot_radiative_fraction_cap = "off"` fail-closed; `"off"` provides clean opt-out; `inert_plume` and legacy `methane_soot_yield` / `soot_sheet_oxidation` auto-fall-back `soot_lsp_prefactor` to `"off"` (scenes with legacy `methane_soot_yield` and no explicit radiative options inherit `0.45 / 2`).
3. **Fuel-record constants & heat-release guard (`FireSimulationRecords`, `FireProductionSourceKernel.h`, `FireCase.cpp`):** `FireSimulationMethaneRecord` exposes single-source C++ constants and accessors (`DefaultMethaneSootLspPrefactorM3PerKGS = 0.68`, `DefaultMethaneSootLtbDiameterNM = 20.0`, `SootLspFormationHeatJPerKGCarbon()`) with fail-closed `>= 0` validation at both record load and `BuildMethaneReactionPacket`. These are C++ defaults rather than CBOR fields so `PhysicalV1()`'s pinned CBOR64 SHA-256 `RecordId()` stays unchanged; Step 2 multi-fuel CBOR records will carry per-fuel values in their schema.
4. **Tier-dependence & qualification caveats:** Documented explicitly in [SIMULATION_SOLVER_CONTRACT.md](SIMULATION_SOLVER_CONTRACT.md) and `FireParameterSchema.cpp` (`soot_lsp_prefactor` doc). The shipped v5 default (`floor_emissivity` unset) is directly qualified at tier 8 in `t8_m068_flooroff` (Table 5c-3: `0.889 mg/s` escaping flux, `12.51%` escape fraction, $\chi_{\text{rad}} = 0.2113$, zero retries). **Remaining empirical caveat:** the Phase 1c tier-10 arm sampled `t = 4.06–6.0 s` (~2.2 s post-pilot) from `r262` `t = 3.0 s` because no late-window (`t >= 10 s`) post-`r264` tier-10 checkpoint exists on disk.
5. **v5 fixture re-pin & stop/resume verification:** Re-pinned `SimulationSceneTest` J fire keys at v5 (`6f2c8ca7…f5fd` / `51a36288…9950`), updated `FireCachePlaybackTest` (`1..5` playable, `0`/`6` refused), regenerated `fire_production_fp64` / `fire_production_trace` source manifests, rebuilt `FireSimulationRecordsTest`, and verified stop/resume byte-for-bit identity both through `FireSolverTest` (uninterrupted + `--stop-after-frames 1` + mid-frame `SIGINT` at step 53, pre-ignition) and on a certified burning tier-6 state (`t = 2.412 s`, `floor_emissivity` unset, `0.104 mg` soot formed / `0.034 mg` oxidized / $\chi_{\text{rad}} = 0.201$: `0` byte differences across the entire `28.08 MB` physical state block between uninterrupted step `+20` and resumed step `+10+10`).

---

## 5d. Multi-Fuel Generalization & Preliminary Tier-6 Propane ($\text{C}_3\text{H}_8$) Check vs. NIST TN 2162r1 (2026-12-06)

The $\mathrm{O}_2$-free nullspace soot closure generalizes directly to any 7-species hydrocarbon fuel $\text{C}_a\text{H}_b$ sharing the 9-component conservative tuple `[rho*Z, FUEL, O2, N2, CO2, H2O, CO, C(gr), H_s]`. For **Propane ($\text{C}_3\text{H}_8$)**:
- Primary combustion: $\text{C}_3\text{H}_8 + 5\,\text{O}_2 \to 3\,\text{CO}_2 + 4\,\text{H}_2\text{O}$ (`LHV = 46.335 MJ/kg`, $s_{\text{st}} = 3.6283\text{ kg O}_2/\text{kg C}_3\text{H}_8$, $Z_{\text{st}} = 0.0603$).
- $\mathrm{O}_2$-free nullspace soot formation: $\text{C}_3\text{H}_8 + 2\,\text{CO}_2 \to 5\,\text{C(gr)} + 4\,\text{H}_2\text{O}$ ($r_F = s_C / s_{\text{st}} = 0.73428\text{ kg C}_3\text{H}_8/\text{kg C}$, $s_{\text{form,CO}_2} = 1.4657\text{ kg CO}_2/\text{kg C}$, reaction heat $r_F\,\text{LHV} - \Delta h_C = +1.26\text{ MJ/kg C} > 0$, strictly zero $\mathrm{O}_2$ consumed).
- Pinned records (`FireSimulationPropaneRecordData.inc`): NASA CEA `thermo.inp` NASA-9 thermochemistry + exact rational rank-3/rank-4 nullspace certificates (`SHA-256 = b00278fa…60ce`), Cantera 3.1.0 `gri30.yaml` PCHIP $\mu(T), k(T)$ (`SHA-256 = a3dd33d2…0692`), Zabetakis 1965 $T_{\text{AIT}} = 723.15\text{ K}$, gas-band $\chi_r = 0.20$. The tier-6 default $A_f = 15\text{ m}^3/(\text{kg}\cdot\text{s})$ is a two-point empirical fit (`22.1×` methane's `0.68`) and is **not** explained by laminar smoke-point scaling (propane/methane smoke-point ratio is `~2×`, not `22×`); the settled 16 s run below does not resolve that. When `soot_lsp_prefactor` is `"off"` (and `methane_soot_yield` is unset), propane forms exact `0.0` soot; the record's `0.0046` field is the NIST TN 2162r1 net escaping reference yield, not a fallback fixed gross yield.

### Table 5d-1: Preliminary Tier-6 Fast-Mode Propane Check vs. NIST TN 2162r1 37 cm / 34.4 kW (`dx = 4.15 cm`, `63x63x72`, uncertified fast mode, `dt <= 4 ms`, `floor_emissivity` unset)

| Run | $A_f$ [m³/(kg·s)] | Status & Window [s] | Retries | HRR [kW] | Peak T [K] | Mean Soot Inv [mg] | Escaping Flux (1.0 m) [mg/s] | Escaping Yield $y_s$ [kg/kg] | Centerline $Y_{\text{soot}}(0.02/0.06/0.14\text{ m})$ [$\times 10^{-4}$] |
|---|---:|---|---:|---:|---:|---:|---:|---:|---|
| Methane v5 ref (tier 6, 30 cm, 33 kW) | 0.68 | settled | 0 | 32.8 | ~1740 | 1.48 | 0.685 | 0.00104 | ~1.4 / 1.4 / 0.9 |
| `nist37_t6_af5` *(failed at end; pre-pin build)* | 5.0 | failed at `5.0 s` (`3.0–5.0` partial) | 0 *(retry log)* | 33.91 (`-1.4%`) | 1752 | 3.73 | 1.034 | 0.00139 | 11.77 / 7.97 / 2.49 |
| `nist37_t6_af15` *(partial, `dt <= 4 ms`, pre-pin)* | 15.0 | sealed partial `2.5–4.5` (`3.5–4.5` 1 s tail) | 0 | 33.69 (`-2.1%`) | 1742 | 11.38 (`8.2` tail) | 2.062 (`2.33` tail) | 0.00278 (`0.00314` tail) | 19.47 / 13.47 / 4.47 |
| **`nist37_t6_af15_settled_pinned`** (**committed uncapped default**, `dt <= 1.646 ms`) | **15.0** | **settled `10.0–16.0` (9,749 steps, 97 frames)** | **0** | **33.59 (`-2.4%`)** | **1717 (abs 1792)** | **4.16 (first/last `4.28 / 3.70`)** | **2.097 @ 1.0 m / 2.097 @ 1.5 m (`+1.0%` halves)** | **0.00283** | **37.68 / 22.68 / 5.90** |
| **NIST TN 2162r1 / MaCFP 37 cm, 34.4 kW** | — | steady | — | **34.4** | ~1750 | — | **3.42** | **0.0046 ± 0.0004** | **6 / 27 / 52** |

Notes and caveats:
- **`nist37_t6_af5` failure disclosure:** `nist37_t6_af5` ran under an earlier pre-pin build (`A_f = 5.0` default) and terminated at `t = 5.0 s` with `failed: cannot serialize complete run checkpoint` (missing `checkpoint.fuelId` in `FireRunDriver.cpp`, fixed before `nist37_t6_af15` and `smoke_seal_cache`); it has no sealed manifest, final checkpoint, or run summary, and its `0` retries come from `retry_attempt_trajectory.csv`.
- **Settled uncapped tier-6 verification (`nist37_t6_af15_settled_pinned`, `t = 0..16.0 s`, 9,749 steps, 97 frames over `10.0–16.0 s`, zero retries, `wall_s = 8,043.6 s`):** Running past `statistics_start_s = 9.56 s` with no `source_step_cap_s` (`dt <= 1.646 ms`, pinned record `b00278fa…60ce`) closes the partial-window, $\chi_{\text{rad}}$, and archived-conservation caveats at tier 6:
  - **Stationarity & puffing:** Escaping soot flux (`+1`-offset convention via retained `propane_step2/analyze_propane_settled_vdb.cpp`) settles at `2.097 mg/s` at both `1.0 m` and `1.5 m` (`y_s = 0.00283`, `61.5%` of NIST `0.0046 ± 0.0004`, half-to-half drift `+1.0%`: `2.087 → 2.107 mg/s`), mean domain inventory over `10.0–16.0 s` is `4.16 mg` (first/last frame values `4.28 / 3.70 mg`, not a monotonic trend), and puffing frequency is `2.634 Hz` (`6.8%` relative error).
  - **Measured total radiative fraction:** `integrated_radiative_fraction = 0.2280` (`integrated_hrr_J = 219.2 kJ`, `+0.028` soot lift above the `0.200` gas-band baseline, outside NIST TN 2162r1's `0.30 ± 0.05`, consistent with tier-6's under-resolved luminous-zone soot inventory).
  - **Centerline profile shape:** Even settled at tier 6, centerline $Y_{\text{soot}}(z)$ decreases monotonically (`37.68 / 22.68 / 5.90 / 1.13 × 10⁻⁴` at `0.02 / 0.06 / 0.14 / 0.30 m`) vs. NIST's rising profile (`6 / 27 / 52 × 10⁻⁴`, `8.8×` low at `0.14 m`).
  - **Archived conservation residuals (`nist37_t6_af15_settled_pinned.log`, 975 checks logged every 10th step):** `max mass_rel = 1.757e-9`, `max C_rel = H_rel = 4.499e-8` (step 1), `max O_rel = 3.535e-9`, `max N_rel = 1.216e-9`, `max energy_rel = 1.325e-8`; final logged check (step 9,741): `C_rel = 9.368e-10`, `H_rel = 8.844e-10`, `energy_rel = 1.266e-9` (`975/975 ok`).
- **Remaining qualification gaps & scene fixture:** Tier-8 (needed to test whether `A_f = 15` and the centerline $Y_{\text{soot}}(z)$ profile / $\chi_{\text{rad}}$ shift at higher resolution as methane did in §5c) and certified non-fast-mode propane runs remain open. `scenes/Tests/Simulation/fire_propane_pool_scene.RISEscene` is an unbaked scene fixture (`frame_origin_s 2.5`, `end_time_s 4.5`, no `source_step_cap_s`).

---

## 5e. Stage W1 Dry Flaming Wood Volatiles (`WOOD_VOL`) & Preliminary Tier-6 Campfire Check (2026-12-06)

Stage W1 extends the 9-component multi-fuel stack to **dry flaming wood pyrolysis volatiles** (`fuel wood`, `preview_only`; condensed-organics `q_cv`/`c_condensed` transport is added as an opt-in companion stream in Stage W2 §5f) and adds per-fuel hot pyrolysis gas injection (`InjectedTemperatureK()`):
- **Surrogate composition (explicitly `preview_only`):** Chosen 25-mole fixed-composition mixture of 9 species present in both pinned Apache-2.0 NASA CEA `thermo.inp` (`fa774657…`) and BSD-3-Clause Cantera 3.1.0 `gri30.yaml` (`06650b1e…`): `4 CH3CHO + 3 CH2O + 2 CH3OH + 5 CO + 3 CO2 + 4 H2O + 2 CH4 + 1 C2H4 + 1 H2` (by mass: 44.8% oxygenated organics standing in for aldehydes/alcohols/acids/oxygenated tars, 19.0% CO, 17.9% CO₂, 9.8% H₂O, 8.4% CH₄/C₂H₄/H₂). Selected to approximate FDS User Guide wood-gas LHV (`16.20` vs `16.4 MJ/kg`) and rough Neves et al. (2011) functional-group mass shares (not drawn from a specific measured table); its `O/C` ratio (`0.96`) is higher than FDS wood gas (`0.74`) and Ritchie (`0.735`).
- **Exact rational stoichiometry & thermochemistry (`FireSimulationWoodRecordData.inc`):** Exact formula $\text{C}_1\text{H}_{52/25}\text{O}_{24/25}$ (`MW = 29.467 kg/kmol`), exact molar-weighted NASA-9 polynomials over `[300, 1000]` and `[1000, 5000]` K, exact Cantera 3.1.0 mixture-averaged PCHIP $\mu(T), k(T)$ (whole transport record `SHA-256 = 4d80f936…8c7f`), primary combustion $\text{WOOD\_VOL} + \tfrac{26}{25}\,\text{O}_2 \to \text{CO}_2 + \tfrac{26}{25}\,\text{H}_2\text{O}$ (`LHV = 16.202 MJ/kg`, $s_{\text{st}} = 1.1294\text{ kg O}_2/\text{kg fuel}$, $Z_{\text{st}} = 0.1710$), and exact rank-3/rank-4 nullspace certificates (whole physical wood CBOR64 record `SHA-256 = ab66d19f…0d04`).
- **$\mathrm{O}_2$-free nullspace soot formation:** $r_F = s_C / s_{\text{st}} = 2.3590\text{ kg fuel}/\text{kg C}$, $s_{\text{form,CO}_2} = 0.1409\text{ kg CO}_2/\text{kg C} > 0$, reaction heat $r_F\,\text{LHV} - \Delta h_C = +5.46\text{ MJ/kg C} > 0$, strictly zero $\mathrm{O}_2$ consumed. With `soot_lsp_prefactor = "off"` (and unset `methane_soot_yield`), wood forms exact `0.0` soot (the record's `0.0020` field is the NIST FCD wood-crib reference yield, not a fallback fixed gross yield).
- **Hot pyrolysis injection & ignition-gate behavior:** `T_inj = 623.15 K` (350 °C dry flaming wood pyrolysis surface temperature, Drysdale 2011 / Babrauskas 2003, carrying its `range [593.15, 653.15] K` uncertainty envelope in the CBOR record), transported directly via `injectedConservative[8]` across both CPU and Metal. `T_AIT = 700.0 K` (`[673.15, 723.15] K`) is a dry-wood solid flaming ignition figure chosen so `T_inj < T_AIT` (not the lower gas-phase autoignition temperature of a 16 mol% acetaldehyde mixture). Because `T_inj (623.15 K) > T_pilot (600.0 K)`, unburnt fuel-rich cells above `600 K` already satisfy the BFS warm-vertex test without waiting for pilot heating; ignition still requires a seed, which occurs around `t ≈ 0.14 s` when the pilot rim ramp crosses `600 K`.

### Table 5e-1: Preliminary Tier-6 Fast-Mode Wood Campfire Check (`0.40 m`, `50 kW`, `dx = 4.82 cm`, `59x59x75`, uncertified fast mode, `floor_emissivity` unset, `+1`-offset flux convention per §5c)

| Run | $A_f$ [m³/(kg·s)] | Step Cap / Record | Steps / Retries | HRR [kW] (`2.5–4.5` / `3.5–4.5` s) | Mean Frame Peak T (Abs Max) [K] | Mean Soot Inv [mg] (`2.5→4.5` / tail) | Escaping Flux (`+1` offset, 1.0 m / 1.5 m) [mg/s] | $y_s$ (1.0 m, per kg volatiles) |
|---|---:|---|---:|---|---|---|---|---|
| `campfire40_t6_af5` *(pre-pin sensitivity)* | 5.0 | `dt <= 4 ms`, pre-pin | 1,516 / 0 | 49.78 (`-0.4%`) / 49.51 | 1758 (1813) | 6.44 (`9.05→5.34` / 5.78) | 1.163 / 2.251 (`0.982 / 0.996` tail) | 0.00038 (`0.00032` tail) |
| `campfire40_t6_af30` *(pre-pin sensitivity)* | 30.0 | `dt <= 4 ms`, pre-pin | 1,500 / 0 | 49.38 (`-1.2%`) / 49.32 | 1737 (1841) | 48.62 (`62.81→38.38` / 43.83) | 3.704 / 15.031 (`3.266 / 3.588` tail) | 0.00120 (`0.00106` tail) |
| **`campfire40_t6_af30_pinned`** (**committed default**, key `0ed97d93db78`) | **30.0** | **uncapped (`dt <= 1.646 ms`), pinned `ab66d19f…0d04`** | **2,738 / 0** | **49.03 (`-1.9%`) / 48.98** | **1748 (1815)** | **39.30 (`55.21→23.02` / 32.30)** | **3.220 / 6.225 (`2.563 / 2.714` tail)** | **0.00104 (`0.00083` tail; `0.00088` @ 1.5 m)** |
| **NIST FCD dry wood cribs / TN 2327r1 Douglas fir** *(per kg solid mass lost)* | — | steady | — | — | — | — | — | **0.00195 ± 0.00031** (cribs) / **0.00455 ± 0.00085** (trees) |

Notes and caveats:
- **Flux convention & analysis script:** All fluxes in Table 5e-1 use the §5c `+1`-offset convention $\sum_{x,y} c(x,y,z)\,w(x+1,y+1,z+1)\,\Delta x^2$ via `analyze_wood_vdb.cpp` retained alongside the caches under `wood_step3/`.
- **Step-size sensitivity (`dt <= 4 ms` vs uncapped `1.646 ms`):** At `A_f = 30.0`, removing the `4 ms` step cap changes mean soot inventory by `-19%` (`48.62 → 39.30 mg`) and tail `1.0 m` escaping flux by `-21.5%` (`3.266 → 2.563 mg/s`). `campfire40_t6_af30_pinned` matches the exact committed scene configuration (`fire_wood_campfire_scene.RISEscene`, key `0ed97d93db78`, `case_record_id = 6c73a207…67da`).
- **Stationarity & partial window:** `2.5–4.5 s` is a non-stationary early post-pilot window (`t_ft ≈ 2.15 s`). Domain soot inventory decayed throughout (`55.21 → 23.02 mg` on the pinned run; `62.81 → 38.38 mg` on capped `af30`), and `1.0 m` tail flux varied strongly between halves (`-44.1%` on capped `af30`, `+12.4%` on pinned `af30`).
- **Yield basis & chosen prefactor:** `A_f = 30.0 m^3/(kg*s)` is an empirical chosen value (not a tight fit), landing tier-6 escaping yield around `43–53%` of NIST FCD wood cribs (`0.00195 ± 0.00031`) without radiative collapse or retries. Note the basis difference: model `y_s` is per kg of injected volatiles, whereas NIST FCD and TN 2327r1 (`0.00455 ± 0.00085` across trees 1–6 in `p6_nist_tn2327r1_douglas_fir.csv`) are per kg of solid wood mass lost.
- **Total $\chi_{\text{rad}}$ is unmeasured:** Because `end_time_s = 4.5 s < statistics_start_s = 10.73 s`, all three runs record `integrated_hrr_J = 0` and `integrated_radiative_fraction = 0`. Tier-8, settled `t >= 10.73 s`, and certified non-fast-mode wood runs have not yet been executed; the resolution-tier dependence documented in §5c applies.
- **Archived conservation residuals (logged every 10th step):** On `campfire40_t6_af30_pinned.log` (274 logged checks across 2,738 steps): `max C_rel = H_rel = 2.005e-8` (step 1), `max energy_rel = 1.516e-8` (step 51), `max mass_rel = 1.844e-9` (step 11), final logged check (step 2,731) `C_rel = 3.23e-10`, `H_rel = 2.95e-10`, `O_rel = 4.09e-10`, `N_rel = 2.13e-10`, `energy_rel = 1.04e-9`. (On capped `campfire40_t6_af30.log`, 150 checks: `max C_rel = H_rel = 4.615e-8` at step 1, `max energy_rel = 9.075e-9` at step 11, `max mass_rel = 1.184e-9`.)
- **Metal/CPU agreement & scene fixture:** The 3-step (~5 ms) tier-4 wood Metal/CPU agreement test covers pre-ignition warm mixing (`T_inj = 623.15 K`, before pilot ignition at ~0.14 s), not active combustion. `scenes/Tests/Simulation/fire_wood_campfire_scene.RISEscene` is an unbaked scene fixture (`0.40 m`, `50 kW`, `frame_origin_s 2.5`, `end_time_s 4.5`, no `source_step_cap_s`) with a render-only 1050 K blackbody glowing char bed (outside the simulated fluid energy budget) and 4 charred crib logs.

---

## 5f. Stage W2 Condensed Organic Wood Smoke (`q_cv`, `c_condensed`, `condensable_yield`, 2026-12-06)

Stage W2 adds a strict-FP, zero-regression **companion condensable-organics stream** (`src/Library/Simulation/Fire/FireCondensableStream.{h,cpp}`) to `fuel wood` under the 2026-12-06 `preview_only` exception recorded in [FIRE_SIM_DATASET_MANIFEST.md](FIRE_SIM_DATASET_MANIFEST.md), implementing the `FIRE_SMOKE_DESIGN.md` §3.4 Clausius–Clapeyron phase-transfer equations and exporting the `"condensed"` OpenVDB channel (`g/m^3`) directly into `FireOpticsPreset::PredictiveV1()`'s existing fresh-flaming wood-smoke Mie optical model (`k_ext(550) = 4.31 m^2/g`, `omega = 0.976`, `g = 0.621`):
- **Surrogate thermophysics (`levoglucosan_clausius_clapeyron_preview_v1`, `preview_only`):** Levoglucosan ($\text{C}_6\text{H}_{10}\text{O}_5$, `W_cv = 162.1424 kg/kmol`, `s_cv = 1.1841 kg O2/kg`), anchored to **Oja & Suuberg (1999)** crystal II vapor pressure (`ln(P/Pa) = 31.19 - 12066/T`, measured over `386–405 K` → `T_sat,ref = 400.0 K`, `p_sat,ref = 2.78709546 Pa`, `L_cv = 618.73 kJ/kg` [`100.32 kJ/mol`, ±5.9%]). **Extrapolation caveat:** the crystal II fit is extrapolated down to plume temperatures averaging `~331 K`, where crystal I applies and the crystal II curve sits `~3.6×` higher in $p_{\text{sat}}$ (small effect on condensed mass at these loadings). **Kabo et al. (2015)** formation enthalpy (`Delta h_cv = 16.820 MJ/kg`) and ThermoML $c_p$ (`1504.85 J/(kg*K)` at `370 K`; archived ThermoML data extends to `384 K`) are carried as reference metadata only and are not used by the one-way companion step.
- **Scope & coupling disclosure (`one_way_companion_preview`):** Active only when `condensable_yield` is set to `(0, 0.10]` on `fuel wood` (`"off"` / `"0"` / unset keeps the 9-component solver, v13 checkpoints, and Methane/Propane/Stage-W1-Wood keys 100% bit-for-bit unchanged; non-wood fuels and `inert_plume` fail closed in `Complete`, `Configure`, and `FireCase`). The companion stream runs identically on both CPU and Metal backends after each accepted step (production `q_cv += y_cond * delta_m_F`, positivity-preserving subcycled MC-limited finite-volume advection + mass-fraction diffusion $\rho D \nabla(\phi/\rho)$ with zero-gradient open-boundary diffusion using the accepted MAC velocity, carrier density, and total diffusivity, and exact §3.4 mixing-limited Clausius–Clapeyron condensation/evaporation), serialized in backward-compatible **v14 checkpoints** (`FireRunCheckpoint`, `FireProductionForce`). Because it is one-way coupled to the 9-row gas state, it omits primary combustion withholding (`~0.5–1.5%` at `y_cond = 0.015`, scaling up to `~10%` at the max allowed `0.10`), `~0.5 K` latent-heat feedback on $T$/$S_{\text{div}}$, and `~0.1–0.3%` `q_cv` molar-density contribution (acceptable for dilute `preview_only` smoke; full two-way 11-row coupling plus the existing `condensed_organics_ir_unclosed` and paired-calorimetry `y_cond` gates remain required for `predictive_qualified`, and `FireSequenceManifest` refuses `"predictive_qualified"` whenever `condensable_stream.kind != "none"` and requires exact `condensed` channel ↔ aerosol record parity).
- **Tier-6 wood smoke verification (`campfire40_w2_cond015_cache`, matching `scenes/Tests/Simulation/fire_wood_smoke_scene.RISEscene`, key `9331f00584b7`, `0.40 m`, `50 kW`, `condensable_yield = 0.015`, uncapped `dt <= 1.646 ms`, `t = 0..4.5 s` [unsettled], `2,738` steps, `33` frames sealed, `0` retries, `wall_s = 2,099.6 s`):**
  - **9-row core parity:** `HRR = 49.03 kW`, mean frame peak `T = 1747.9 K` (abs max `1814.5 K`), soot carbon `meanInv = 39.30 mg` / net `flux(1.0 m) = 3.197 mg/s` (`2.545 mg/s` tail), `FAST_CONSERVATION` (`274` checks): `max mass = 1.844e-9`, `max C/H = 2.005e-8`, `max E = 1.516e-8` — identical to Stage W1 `campfire40_t6_af30_pinned`.
  - **Clausius–Clapeyron phase separation & height growth (unsettled `4.5 s` run, `+1`-offset net signed flux via retained `wood_step3/analyze_wood_smoke_vdb.cpp`):** Peak condensed density inside the hot flame (`T > 800 K`) is **exact `0.000000 g/m^3`** (overall peak `0.0574 g/m^3`); across all 33 frames no voxel above **`420.4 K`** holds more than `0.1 mg/m^3`, and condensate mass-weighted mean plume temperature is **`330.8 K`**. In the `3.5–4.5 s` tail, net condensed flux grows **`2.16×`** between `1.0 m` (`2.849 mg/s`, `y = 0.00092`) and `1.5 m` (`6.167 mg/s`, `y = 0.00200`) while non-condensing soot stays nearly flat (`2.545 → 2.705 mg/s`, `1.06×`), confirming genuine plume cooling condensation (`meanInv = 45.45 mg` tail / `46.19 mg` full; full `2.5–4.5 s` window gives `2.169 → 6.778 mg/s = 3.12×`, inflated by the `2.5–3.0 s` ignition puff where non-condensing soot also rises `1.94×`).
  - **Mass conservation & Oxford ARIA mid-IR cooling bound (`campfire40_w2_cond015.log`, `274` logged checks every 10th step across `2,738` steps, fail-closed `<= 1e-6` enforced every step):** `CONDENSABLE_CONSERVATION` max relative error **`2.664e-14`** (step 2,731: `202.22 mg` produced = `45.07 mg` vapor + `42.37 mg` condensed + `114.78 mg` outflow, `rel_err = 1.810e-14`). Using the conservative Oxford ARIA (Sutherland & Khanna 1991, 2–19 µm) Planck-mean upper bound $\kappa_{P,\max} = 250\text{ m}^2/\text{kg}$ (narrowband Rayleigh peaks near `340 m^2/kg` at `5.71 um`, while the `300–500 K` Planck mean is `~47–94 m^2/kg`), total condensed-organic mid-IR thermal emission peaks at **`14.49 W`** (**`0.029%`** of the `50 kW` fire, `< 0.15%` of flame radiative loss), confirming thermal-cooling negligibility while keeping `predictive` mode fail-closed.

---

## 6. Verification & Unit Tests

- `FireSimulationRecordsTest` & `FireSimulationSolverTest`: fuel-record v5 C++ defaults (`0.68 m^3/(kg*s)`, `20 nm`) and non-negative formation-heat guard; parser bounds for `soot_lsp_prefactor`, `soot_ltb_mixing_cap` (default `1`, `"0"`/`"1"`, fail-closed on malformed), and `soot_ltb_diameter_nm` (default `20.0`, `[5, 100]`, fail-closed); rich-window bounds (`Z <= 1.5 Z_st`, `Z >= 2.8 Z_st`, `T <= 1000 K`, `CO2 == 0`, `!primaryEligible`) and smooth $C^1$ turn-on ramp (`r(1001 K) < 1e-3 * r(1450 K)`); Lee–Thring–Beér temperature monotonicity (`> 6×` from `1500 → 1300 K`, `> 50×` from `1500 → 1100 K`), exact $1/d_p$ scaling, and `mixcap = 1` vs `0` ordering; truly $\mathrm{O}_2$-free rich cell forming soot with $\Delta q_{\mathrm{O}_2} = 0$ and non-negative $\mathrm{CO}_2$; exact mass / `C,H,O,N` / `O2` / `CO2` / enthalpy / `gasHeatReleaseWPerM3 >= 0` / `ValidateFrozenMethaneSourcePacketLedger` closure; shared $\mathrm{O}_2$ limiter (primary + LTB oxidation sharing scarce $\mathrm{O}_2$ while $\mathrm{O}_2$-free formation stays independent); shared fuel limiter + binding $\mathrm{CO}_2$-cap equality (`grossCarbonFormed == co2 / s_form_CO2`); Binary32 cap-binding grid pass (`CertifiedBinary32SourcePacket` + ledger); temperature-ceiling bisection at reduced extent (formed share preserved, ledger closes); Binary32 grid pass with `soot_self_absorption=2` and identical formation/oxidation across radiation modes `off / 0 / 1 / 2`; fail-closed mutual-exclusion guards.
- `FireCaseTest`: unauthored cases keep the pre-v5 `r57` `caseRecordId` (`ca67e578…13cd`); v5 `soot_closure` (`lsp_o2free_ltb_v1` / `r273_soot_radiation_v1`) produces distinct `caseRecordId`s across `(A_f, mixcap, d_p, radCap, selfAbs)`, round-trips byte-identically through `ValidateMethaneEnvelopeV1`, and fails closed on invalid values.
- `FireCachePlaybackTest`: versions `1..5` pass playback's version gate; `0` and `6` are refused.
- `FireSolverTest`, `SimulationSceneSuiteTest`, `FireCPUBackendTest` (including `--agreement 10`), `FireSequenceTest`, `FireProductionCalibrationTest`, `FireProductionSolverTest`, `SceneEditorSuggestionsTest`, `BuildParityTest`: v5 defaults normalize identically to explicit parameters (`0.68 / 1 / 20 / 0.45 / 2`), scene-level fallback paths (`inert_plume`, `methane_soot_yield`, `soot_sheet_oxidation`, `soot_radiative_fraction_cap off`) and empty-string programmatic CBOR match `FireSolver::Configure`, stray `RISE_FIRE_SOOT_LSP_*` / `RISE_FIRE_SOOT_LTB_*` env vars are ignored on the solver/scene path, radiative-coupling enforcement refuses active LSP with `soot_radiative_fraction_cap = "off"`, uninterrupted + `--stop-after-frames 1` + mid-frame `SIGINT` stop/resume under v5 defaults produces byte-identical native caches, VDB frames, manifests, and final fire checkpoints, and the CPU backend bakes and renders `fire_campfire_scene` under v5 and agrees with Metal to binary32 rounding over 10 steps.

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
