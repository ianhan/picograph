#!/usr/bin/env python3
"""Replay PICOMEM2 ISA byte writes through the compiled firmware and PIO."""
import argparse
import json
from pathlib import Path

from isa_sim.simulation import HostTiming, Simulation


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--elf', type=Path, required=True)
    parser.add_argument('--scenario', choices=('doom-back','doom-front','chain4'), default='doom-back')
    parser.add_argument('--writes', type=int, default=64)
    parser.add_argument('--plane', type=int, choices=range(4), default=0)
    parser.add_argument('--ready-period', type=float, default=43.2, help='Assumed host ready-sampling period in RP2350 clocks')
    parser.add_argument('--minimum-strobe', type=int, default=180, help='Assumed minimum host strobe in RP2350 clocks')
    parser.add_argument('--idle-clocks', type=int, default=45, help='Assumed host gap between byte strobes')
    parser.add_argument('--ready-to-release-clocks', type=int, default=0,
                        help='Assumed completion phase from ready acceptance to MEMW release in RP2350 clocks (default: 0)')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    if not 1 <= args.writes <= 8192:
        parser.error('--writes must be 1..8192')
    if args.ready_to_release_clocks < 0:
        parser.error('--ready-to-release-clocks must be nonnegative')
    result = Simulation(args.elf, args.scenario, args.writes, args.plane,
                        HostTiming(ready_period=args.ready_period,
                                   minimum_strobe=args.minimum_strobe,
                                   idle_clocks=args.idle_clocks,
                                   ready_to_release_clocks=args.ready_to_release_clocks)).run()
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(result,indent=2)+'\n')
    print(f"{args.scenario}: {result['writes']} correct completed writes; {result['instructions']} ARM instructions")
    print('Modeled mean ns:', result['modeled_mean_ns'])
    print(f"Modeled saturated throughput: {result['modeled_bytes_per_ms']:.1f} bytes/ms under the supplied host timing")
    print(result['limitation'])


if __name__ == '__main__':
    main()
