#!/usr/bin/env python3
"""Independent Phase 3 generator gates; no renderer or Metal required."""
import copy
import hashlib
import json
import math
from pathlib import Path
import sys
import unittest
from fractions import Fraction

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import generate_fire_simulation_records as records

DATA = ROOT / 'docs/data'
PULLS = DATA / 'source_pulls'


def rational(value):
    return Fraction(int(value['numerator']), int(value['denominator']))


def matrix(value):
    return [[rational(x) for x in row] for row in value['entries']]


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

    def test_water_bridge_and_common_domain(self):
        for fuel in self.constants:
            p=self.payload(fuel); species={s['species_id']:s for s in p['species']}; water=species['H2O']; liquid=species['H2O(l)']
            self.assertEqual('aerosol_liquid',liquid['phase'])
            segs=liquid['cp_hs_model']['segments']
            self.assertEqual([250.,373.15,500.,1000.], [s['temperature_min_K'] for s in segs])
            self.assertGreater(segs[1]['certified_cp_lower_J_per_kg_K'],1900.)
            for s in p['species']:
                self.assertAlmostEqual(0.,evaluate(s,300.)[1],delta=1e-7)
                self.assertEqual([250.,5000.],s['cp_hs_model']['temperature_domain_K'])
                self.assertGreater(evaluate(s,250.)[0],0.)
            for t in [250.,275.,300.,373.15,400.,450.,500.,1000.,3000.,5000.]:
                latent=2438000.+evaluate(water,t)[1]-evaluate(liquid,t)[1]
                self.assertGreaterEqual(latent,2110000.)
            for left,right in zip(segs,segs[1:]):
                t=left['temperature_max_K']; factor=records.R_KMOL/liquid['molecular_weight_kg_per_kmol']['value']
                self.assertAlmostEqual(factor*records.cp_over_r(left['coefficients'],t),factor*records.cp_over_r(right['coefficients'],t),delta=1e-7)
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

if __name__ == '__main__':
    unittest.main()
