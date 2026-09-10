#!/usr/bin/env python3
"""Compare full VRAM and PSX drawing budgets with the flat-memory GPU."""
from pathlib import Path
import subprocess


def main():
    root = Path(__file__).resolve().parents[1]
    build = root / 'build/psx-sram/raster-compare'
    build.mkdir(parents=True, exist_ok=True)
    beetle = root / 'lib/beetle-psx-gpu'
    includes = [root / 'src', root / 'src/modules/psx/beetle_shim', beetle,
                beetle / 'rhi', beetle / 'pgxp', beetle / 'mednafen',
                beetle / 'mednafen/psx', beetle / 'libretro-common/include']
    objects = root / 'tests/host/build'
    subprocess.run(['make', '-C', str(root / 'tests/host'), '-j4',
                    'build/gpu.o', 'build/gpu_tier.o', 'build/gpu_polygon_sub.o',
                    'build/beetle_env.o', 'build/psx_vram_tier.o'], check=True)
    for name, external in [('flat', False), ('tier', True)]:
        command = ['c++', '-O2', '-g', *[f'-I{p}' for p in includes]]
        if external:
            command += ['-DPICOGRAPH_EXTERNAL_VRAM=1']
        command += [str(root / 'tests/host/psx_raster_compare.cpp'),
                    str(objects / ('gpu_tier.o' if external else 'gpu.o')),
                    str(objects / 'gpu_polygon_sub.o'), str(objects / 'beetle_env.o'),
                    str(objects / 'psx_vram_tier.o'), '-lm', '-o', str(build / name)]
        subprocess.run(command, check=True)
        subprocess.run([str(build / name), str(build / (name + '.bin'))], check=True)
    flat = (build / 'flat.bin').read_bytes()
    tier = (build / 'tier.bin').read_bytes()
    assert len(flat) == 1024 * 1024 + 512 * 4
    assert flat == tier, f'{sum(x != y for x, y in zip(flat, tier))} bytes differ'
    print('PASS: 512 drawing budgets and all 1 MiB of VRAM match the flat-memory GPU '
          '(clipping, offsets, masks, blend modes, interlace, sprites, triangles)')


if __name__ == '__main__':
    main()
