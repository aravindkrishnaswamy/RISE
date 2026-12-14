#!/usr/bin/env python3
"""Independent Phase 3 generator gates; no renderer or Metal required."""
import ast
import copy
import hashlib
import json
import math
import operator
from pathlib import Path
import sys
import tempfile
import subprocess
import unittest
from fractions import Fraction

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import generate_fire_simulation_records as records

DATA = ROOT / 'docs/data'
PULLS = DATA / 'source_pulls'
TRANSPORT = PULLS / 'fire_sim_v2_low_temp_transport_v1.json'


def rational(value):
    return Fraction(int(value['numerator']), int(value['denominator']))


def matrix(value):
    return [[rational(x) for x in row] for row in value['entries']]


def transport_value(equation, quantity, variables):
    """Interpret only names and arithmetic in a V2 transport declaration."""
    lhs, rhs = equation.split('=')
    if lhs != quantity:
        raise AssertionError(f'expected {quantity}, got {equation}')
    operators = {ast.Add: operator.add, ast.Mult: operator.mul, ast.Div: operator.truediv}

    def value(node):
        if isinstance(node, ast.Name) and node.id in variables:
            return variables[node.id]
        if isinstance(node, ast.BinOp) and type(node.op) in operators:
            return operators[type(node.op)](value(node.left), value(node.right))
        raise AssertionError(f'unsupported transport expression in {equation}')

    return value(ast.parse(rhs, mode='eval').body)


def evaluate(species, temperature):
    model = species['cp_hs_model']
    for segment in model['segments']:
        if segment['temperature_min_K'] <= temperature <= segment['temperature_max_K']:
            a = segment['coefficients']
            factor = records.R_KMOL / species['molecular_weight_kg_per_kmol']['value']
            return (factor * records.cp_over_r(a, temperature),
                    factor * records.cp_antiderivative(a, temperature) + segment['hs_offset_J_per_kg'])
    raise AssertionError('temperature outside independent oracle domain')


class V2RecordGeneratorTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.snapshot = json.loads((PULLS/'fire_sim_open_sources_v1.json').read_text())
        cls.propane = json.loads((PULLS/'fire_sim_propane_source_v1.json').read_text())
        cls.wood = json.loads((PULLS/'fire_sim_wood_source_v1.json').read_text())
        cls.constants = {fuel: json.loads((DATA/f'fire_fuel_{fuel}_v1.draft.json').read_text())
                         for fuel in ('methane','propane','wood')}

    def payload(self, fuel):
        self.assertTrue(hasattr(records, 'v2_fuel_payload'), 'V2_FUEL: generator entry point missing')
        return records.v2_fuel_payload(fuel, self.snapshot, self.constants[fuel],
                                      {'methane':None,'propane':self.propane,'wood':self.wood}[fuel])

    def test_v1_all_embedded_bytes_unchanged(self):
        variants = [
            ('FireSimulationRecordData.inc', records.generate(PULLS/'fire_sim_open_sources_v1.json', DATA/'fire_fuel_methane_v1.draft.json')),
            ('FireSimulationPropaneRecordData.inc', records.generate_propane(PULLS/'fire_sim_open_sources_v1.json', PULLS/'fire_sim_propane_source_v1.json', DATA/'fire_fuel_propane_v1.draft.json')),
            ('FireSimulationWoodRecordData.inc', records.generate_wood(PULLS/'fire_sim_open_sources_v1.json', PULLS/'fire_sim_wood_source_v1.json', DATA/'fire_fuel_wood_v1.draft.json')),
        ]
        for name, generated in variants:
            self.assertEqual((ROOT/'src/Library/Utilities'/name).read_bytes(), generated.encode(), name)

    def test_three_stream_exact_ranks_and_physical_directions(self):
        for fuel in self.constants:
            p = self.payload(fuel)
            self.assertEqual([250.,5000.], p['common_temperature_domain_K'])
            self.assertEqual(8, len(p['species_order']))
            self.assertEqual('H2O(l)', p['species_order'][-1])
            self.assertEqual(0, rational(p['ambient_state']['mass_fractions'][-1]))
            for key, rank in [('conservative_reconstruction_v2',3),('nonadvective_flux_projection_v2',4)]:
                certificate=p[key]; a=matrix(certificate['constraint_matrix']); basis=matrix(certificate['exact_nullspace']['basis'])
                self.assertEqual(rank, records.exact_rank(a)); self.assertEqual(10,len(a[0]))
                self.assertEqual([[Fraction(0)]*len(basis[0]) for _ in a], records.matrix_multiply(a,basis))
            a=matrix(p['conservative_reconstruction_v2']['constraint_matrix'])
            for direction in p['physical_kernel_consistency']['physical_directions']:
                q=[[rational(v)] for v in direction['state_delta']]
                self.assertEqual([[Fraction(0)] for _ in a], records.matrix_multiply(a,q), direction['name'])
            bounds=p['admissibility_bounds_v2']
            self.assertEqual(13,len(bounds['rows']))
            self.assertEqual(11,len(bounds['state_order']))

    def test_water_formation_enthalpy_recovers_latent_heat_at_300K(self):
        # Appendix A §2.1 anchors latent heat at 300 K, but formation
        # enthalpies are tabulated at 298.15 K. Integrate the frozen NASA-9
        # vapor Cp directly by Simpson's rule, independent of the generator.
        vapor = next(s for s in self.snapshot['nasa_cea']['thermochemistry'] if s['name'] == 'H2O')
        mw = vapor['molecular_weight_kg_per_kmol']
        segment = next(s for s in vapor['segments']
                       if s['temperature_min_K'] <= 298.15 and s['temperature_max_K'] >= 300.)

        def vapor_cp(t):
            terms = (a * t**(i - 2) for i, a in enumerate(segment['coefficients'][:7]))
            return 8314.46261815324 * math.fsum(terms) / mw

        delta_t = 300. - 298.15
        vapor_gain = delta_t * (vapor_cp(298.15) + 4 * vapor_cp(299.075) + vapor_cp(300.)) / 6
        liquid_gain = 4180. * delta_t
        hf = 'formation_enthalpy_J_per_kmol_298p15K'
        for fuel in self.constants:
            with self.subTest(fuel=fuel):
                species = {s['species_id']: s for s in self.payload(fuel)['species']}
                liquid = species['H2O(l)']
                self.assertEqual(mw, liquid['molecular_weight_kg_per_kmol']['value'])
                self.assertEqual(vapor[hf], species['H2O'][hf]['value'])
                self.assertEqual(2438000., liquid['latent_heat_reference_J_per_kg'])
                latent_298 = (vapor[hf] - liquid[hf]['value']) / mw
                self.assertAlmostEqual(2438000., latent_298 + vapor_gain - liquid_gain,
                                       delta=1e-7, msg='water formation enthalpies imply wrong L_v(300 K)')

    def test_water_bridge_and_common_domain(self):
        for fuel in self.constants:
            p=self.payload(fuel); species={s['species_id']:s for s in p['species']}; water=species['H2O']; liquid=species['H2O(l)']
            self.assertEqual('aerosol_liquid',liquid['phase'])
            segs=liquid['cp_hs_model']['segments']
            self.assertEqual([250.,373.15,500.,1000.], [s['temperature_min_K'] for s in segs])
            self.assertGreaterEqual(segs[1]['certified_cp_lower_J_per_kg_K'],1948.1)
            for s in p['species']:
                self.assertAlmostEqual(0.,evaluate(s,300.)[1],delta=1e-7)
                self.assertEqual([250.,5000.],s['cp_hs_model']['temperature_domain_K'])
                self.assertGreater(evaluate(s,250.)[0],0.)
            for t in [250.,275.,300.,373.15,400.,450.,500.,1000.,3000.,5000.]:
                latent=2438000.+evaluate(water,t)[1]-evaluate(liquid,t)[1]
                self.assertGreaterEqual(latent,2110000.)
            for left,right in zip(segs,segs[1:]):
                t=left['temperature_max_K']; factor=records.R_KMOL/liquid['molecular_weight_kg_per_kmol']['value']
                if t in (373.15,500.):
                    self.assertAlmostEqual(factor*records.cp_over_r(left['coefficients'],t),factor*records.cp_over_r(right['coefficients'],t),delta=1e-7)
                    self.assertAlmostEqual(factor*records.cp_derivative(left['coefficients'],t),factor*records.cp_derivative(right['coefficients'],t),delta=1e-7)
                else:
                    # Frozen CEA H2O has a4.94e-7 Cp mismatch at1000K.
                    # The contract preserves those coefficients, not a new fit.
                    raw=next(x for x in self.snapshot['nasa_cea']['thermochemistry'] if x['name']=='H2O')
                    self.assertEqual(raw['segments'][0]['coefficients'],left['coefficients'])
                    self.assertEqual(raw['segments'][1]['coefficients'],right['coefficients'])
                hleft=factor*records.cp_antiderivative(left['coefficients'],t)+left['hs_offset_J_per_kg']
                hright=factor*records.cp_antiderivative(right['coefficients'],t)+right['hs_offset_J_per_kg']
                self.assertAlmostEqual(hleft,hright,delta=1e-7)

    def test_reference_segment_anchors_both_directions(self):
        self.assertTrue(hasattr(records,'clipped_thermo_species_v2'),'V2_ANCHOR: missing reference-aware clipping')
        source={'name':'synthetic','formula':{'H':2.},'molecular_weight_kg_per_kmol':2.,'formation_enthalpy_J_per_kmol_298p15K':0.,'source_header':'independent piecewise constant oracle','segments':[
            {'temperature_min_K':250.,'temperature_max_K':275.,'coefficients':[0.,0.,2.,0.,0.,0.,0.,0.,0.]},
            {'temperature_min_K':275.,'temperature_max_K':5000.,'coefficients':[0.,0.,3.,0.,0.,0.,0.,0.,0.]}]}
        p=records.clipped_thermo_species_v2(source,250.,5000.,300.)
        self.assertAlmostEqual(-125.*records.R_KMOL/2.,evaluate(p,250.)[1],delta=1e-7)
        self.assertEqual(0.,evaluate(p,300.)[1])

    def test_low_temperature_transport_requires_real_sidecar(self):
        self.assertTrue(hasattr(records,'v2_transport_payload'),'V2_TRANSPORT: missing fail-closed sidecar path')
        with self.assertRaisesRegex(ValueError,'sidecar'):
            records.v2_transport_payload('methane',self.snapshot,None,None)

    def test_all_continuations_join_value_and_slope(self):
        for fuel in self.constants:
            for species in self.payload(fuel)['species']:
                if 'v2_continuation' not in species:
                    continue
                segments=species['cp_hs_model']['segments']; left,right=segments[:2]
                self.assertEqual(300.,left['temperature_max_K'])
                factor=records.R_KMOL/species['molecular_weight_kg_per_kmol']['value']
                self.assertAlmostEqual(factor*records.cp_over_r(left['coefficients'],300.),factor*records.cp_over_r(right['coefficients'],300.),delta=1e-7)
                self.assertAlmostEqual(factor*records.cp_derivative(left['coefficients'],300.),factor*records.cp_derivative(right['coefficients'],300.),delta=1e-7)

    def test_low_temperature_transport_validator_and_frozen_tail(self):
        # Synthetic values test the schema and concatenation contract only;
        # these are not physical data and are never written as a source sidecar.
        sidecar={'schema_version':1,'source_kind':'fire_sim_v2_low_temp_transport',
                 'cantera_version':'3.1.0','cantera_gri30_yaml_sha256':records.EXPECTED_SOURCE_SHA256['cantera_gri30_yaml'],
                 'pressure_Pa':101325.,'temperatures_K':[250.,275.],
                 'columns':['temperature_K','viscosity_Pa_s','conductivity_W_m_K'],
                 'tables':{name:[[250.,1e-5,.01],[275.,1.1e-5,.011]] for name in records.PROPANE_TRANSPORT_NAMES+('WOOD_VOL',)}}
        for fuel,source in [('methane',None),('propane',self.propane),('wood',self.wood)]:
            result=records.v2_transport_payload(fuel,self.snapshot,source,sidecar)
            base=(records.transport_payload(self.snapshot) if fuel=='methane' else records.propane_transport_payload(self.snapshot,source) if fuel=='propane' else records.wood_transport_payload(self.snapshot,source))
            self.assertEqual([250.,3000.],result['common_temperature_domain_K'])
            for actual,old in zip(result['species'],base['species']):
                for key in ('viscosity_model','conductivity_model'):
                    self.assertEqual(111,len(actual[key]['rows']))
                    self.assertEqual(old[key]['rows'],actual[key]['rows'][2:])
                    self.assertEqual('clamp',actual[key]['table_metadata']['out_of_domain_policy'])
        bad=copy.deepcopy(sidecar);bad['tables']['H2O'][0][1]=-1
        with self.assertRaises(ValueError): records.validate_v2_low_temp_transport(bad)
        bad=copy.deepcopy(sidecar);del bad['tables']['C3H8']
        with self.assertRaises(ValueError): records.validate_v2_low_temp_transport(bad)
        bad=copy.deepcopy(sidecar);bad['cantera_gri30_yaml_sha256']='0'*64
        with self.assertRaises(ValueError): records.validate_v2_low_temp_transport(bad)
        bad=copy.deepcopy(sidecar);bad['tables']['H2O'][0][0]=275.
        with self.assertRaises(ValueError): records.validate_v2_low_temp_transport(bad)
        with self.assertRaises(ValueError): records.validate_v2_low_temp_transport([])

    def test_invalid_thermo_input_refuses(self):
        raw=next(s for s in self.snapshot['nasa_cea']['thermochemistry'] if s['name']=='H2O')
        bad=copy.deepcopy(raw);bad['segments'][1]['temperature_min_K']+=1
        with self.assertRaises(ValueError): records.clipped_thermo_species_v2(bad,250.,5000.,300.)
        bad=copy.deepcopy(raw);bad['molecular_weight_kg_per_kmol']=0.
        with self.assertRaises(ValueError): records.clipped_thermo_species_v2(bad,250.,5000.,300.)
        with self.assertRaises(ValueError): records.clipped_thermo_species_v2(raw,250.,5000.,100.)

    def test_v2_transport_viscosity_uses_total_mixture_density(self):
        # Appendix A 2.2.3 requires mu_eff = mu_mol + rho_tot * nu_t.
        # These synthetic knots exercise record construction only; no physical
        # transport sidecar is produced or claimed by this regression test.
        sidecar = {
            'schema_version': 1,
            'source_kind': 'fire_sim_v2_low_temp_transport',
            'cantera_version': '3.1.0',
            'cantera_gri30_yaml_sha256': records.EXPECTED_SOURCE_SHA256['cantera_gri30_yaml'],
            'pressure_Pa': 101325.,
            'temperatures_K': [250., 275.],
            'columns': ['temperature_K', 'viscosity_Pa_s', 'conductivity_W_m_K'],
            'tables': {name: [[250., 1e-5, .01], [275., 1.1e-5, .011]]
                       for name in records.PROPANE_TRANSPORT_NAMES + ('WOOD_VOL',)},
        }
        for fuel, source in [('methane', None), ('propane', self.propane), ('wood', self.wood)]:
            with self.subTest(fuel=fuel):
                result = records.v2_transport_payload(fuel, self.snapshot, source, sidecar)
                viscosity = result['effective_viscosity_relationship']['value']
                diffusivity = result['molecular_diffusivity_relationship']['value']
                # With 1 kg/m³ gas, adding 9 kg/m³ mist increases the SGS
                # viscosity term tenfold and divides D_mol by ten (§2.2.3).
                for mist, expected_sgs, expected_d in [(0, 1, Fraction(1, 40000)),
                                                       (9, 10, Fraction(1, 400000))]:
                    with self.subTest(mist=mist):
                        inputs = dict(rho_g=1, rho_tot=1 + mist, nu_sgs=1,
                                      mu_mol=Fraction(1, 50000), Sc=Fraction(4, 5))
                        self.assertEqual(inputs['mu_mol'] + expected_sgs,
                                         transport_value(viscosity, 'mu_eff', inputs), viscosity)
                        self.assertEqual(expected_d,
                                         transport_value(diffusivity, 'D_mol', inputs), diffusivity)
                self.assertEqual(
                    'mu_eff=mu_mol+rho_tot*nu_sgs',
                    result['effective_viscosity_relationship']['value'],
                    'V2 co-moving mist must contribute to the SGS momentum viscosity: '
                    'rho_g=1, rho_mist=9, nu_sgs=1 requires mu_mol+10, not mu_mol+1')

    def test_generation_requires_sidecar_or_explicit_thermo_only(self):
        args=(PULLS/'fire_sim_open_sources_v1.json',DATA/'fire_fuel_methane_v1.draft.json','methane')
        with self.assertRaisesRegex(ValueError,'sidecar'):
            records.generate_v2(*args)
        generated=records.generate_v2(*args,thermo_only=True)
        self.assertIn('kFireSimMethanePhysicalV2',generated)
        self.assertIn('kFireSimGasMethaneV2',generated)
        self.assertIn('kFireSimAerosolMethaneV2',generated)
        self.assertNotIn('kFireSimTransportMethaneV2',generated)
        self.assertEqual(generated,records.generate_v2(*args,thermo_only=True))

    def test_committed_transport_source_identity(self):
        # Pin the canonical data so reformatting JSON does not change its identity.
        sidecar = json.loads(TRANSPORT.read_text(encoding='utf-8'))
        self.assertEqual(hashlib.sha256(records.encode(sidecar)).hexdigest(),
                         'eec8ba6bdf973890b04309f3df7c9ecfea75fee5cdf56e1c9da3d11c4b280b06')

    def test_committed_v2_records_match(self):
        for fuel in self.constants:
            with self.subTest(fuel=fuel):
                source = None if fuel == 'methane' else PULLS / f'fire_sim_{fuel}_source_v1.json'
                constants = DATA / f'fire_fuel_{fuel}_v1.draft.json'
                path = ROOT / 'src/Library/Utilities' / f'FireSimulation{fuel.capitalize()}V2RecordData.inc'
                generated = records.generate_v2(PULLS / 'fire_sim_open_sources_v1.json',
                                                constants, fuel, source, TRANSPORT)
                self.assertIn(f'kFireSimTransport{fuel.capitalize()}V2', generated)
                self.assertEqual(path.read_bytes(), generated.encode())

    def test_full_transport_cli_for_every_fuel(self):
        # Both platform runners invoke this test without needing Cantera installed.
        for fuel in self.constants:
            with self.subTest(fuel=fuel):
                command = [sys.executable, str(ROOT / 'tools/generate_fire_simulation_records.py'),
                           '--check', '--v2', '--v2-low-temp-transport', str(TRANSPORT),
                           f'--{fuel}-constants', str(DATA / f'fire_fuel_{fuel}_v1.draft.json')]
                if fuel != 'methane':
                    command.extend([f'--{fuel}-source', str(PULLS / f'fire_sim_{fuel}_source_v1.json')])
                command.extend([str(PULLS / 'fire_sim_open_sources_v1.json'),
                                str(ROOT / 'src/Library/Utilities' / f'FireSimulation{fuel.capitalize()}V2RecordData.inc')])
                result = subprocess.run(command, capture_output=True, text=True)
                self.assertEqual(result.returncode, 0, result.stderr)

    def test_cli_missing_sidecar_and_stale_check_fail(self):
        with tempfile.TemporaryDirectory(prefix='phase3-record-test-') as directory:
            self.assertEqual(Path(tempfile.gettempdir()).resolve(), Path(directory).resolve().parent)
            output=Path(directory)/'record.inc'
            cmd=[sys.executable,str(ROOT/'tools/generate_fire_simulation_records.py'),'--v2',
                 '--methane-constants',str(DATA/'fire_fuel_methane_v1.draft.json'),
                 str(PULLS/'fire_sim_open_sources_v1.json'),str(output)]
            missing=subprocess.run(cmd,capture_output=True,text=True)
            self.assertNotEqual(0,missing.returncode)
            self.assertIn('sidecar',missing.stderr)
            self.assertFalse(output.exists())
            output.write_text('// stale fixture')
            stale=subprocess.run(cmd[:3]+['--v2-thermo-only','--check']+cmd[3:],capture_output=True,text=True)
            self.assertNotEqual(0,stale.returncode)
            self.assertIn('is stale',stale.stderr)

if __name__ == '__main__':
    unittest.main()
