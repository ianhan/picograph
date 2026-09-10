#!/usr/bin/env python3
"""Compare compiled ISA write paths under identical explicit simulation inputs."""
import argparse
import hashlib
import json
from pathlib import Path

from isa_sim.simulation import HostTiming, Simulation


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--elf', type=Path, action='append', required=True)
    parser.add_argument('--writes', type=int, default=256)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    if len(args.elf) < 2 or not 8 <= args.writes <= 8192:
        parser.error('Supply at least two ELFs and 8..8192 writes')
    args.output.mkdir(parents=True, exist_ok=True)
    baselines = {}
    reports = []
    for elf in args.elf:
        build = elf.parent.name
        for scenario in ('doom-back', 'doom-front', 'chain4'):
            runs = []
            for plane in range(4):
                simulation = Simulation(elf, scenario=scenario, writes=args.writes, plane=plane)
                result = simulation.run()
                image = bytes(simulation.uc.mem_read(simulation.vram, simulation.vram_size))
                key = scenario, plane
                if key in baselines and image != baselines[key]:
                    raise RuntimeError(f'VRAM differs for {build}/{scenario}/plane{plane}')
                baselines.setdefault(key, image)
                result['elf_sha256'] = hashlib.sha256(elf.read_bytes()).hexdigest()
                (args.output/f'{build}-{scenario}-{plane}.json').write_text(json.dumps(result,indent=2)+'\n')
                runs.append(result)
            row = {'build': build, 'scenario': scenario, 'writes_verified': args.writes*4,
                   'mean_ns': {key: sum(r['modeled_mean_ns'][key] for r in runs)/4
                               for key in runs[0]['modeled_mean_ns']},
                   'modeled_bytes_per_ms': sum(r['modeled_bytes_per_ms'] for r in runs)/4,
                   'instructions_per_write': sum(r['instructions'] for r in runs)/(args.writes*4),
                   'timing_assumptions': runs[0]['timing_assumptions'],
                   'host_timing': runs[0]['host_timing']}
            reports.append(row)
            print(f"{build} {scenario}: wait {row['mean_ns']['wait_clocks']:.1f} ns, "
                  f"handler {row['mean_ns']['handler_clocks']:.1f} ns; "
                  f"{row['instructions_per_write']:.1f} instructions/write; "
                  f"{row['modeled_bytes_per_ms']:.1f} modeled bytes/ms", flush=True)
    (args.output/'summary.json').write_text(json.dumps(reports,indent=2)+'\n')
    print('All compared VRAM images match. Times/throughput are model outputs, not hardware results.')


if __name__ == '__main__':
    main()
