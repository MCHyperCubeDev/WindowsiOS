import os
import pathlib
import struct
import subprocess
import sys


def main():
    arguments = sys.argv[1:]
    shader = next(argument for argument in arguments if pathlib.Path(argument).suffix in {
        '.comp', '.frag', '.geom', '.vert', '.tesc', '.tese'
    })
    symbol = arguments[arguments.index('--vn') + 1]
    output = arguments[arguments.index('-o') + 1]
    depfile = arguments[arguments.index('--depfile') + 1]
    target_env = arguments[arguments.index('--target-env') + 1]
    binary = output + '.spv'
    stage = pathlib.Path(shader).suffix[1:]
    glslc = os.environ['GLSLC_PATH']
    subprocess.run([
        glslc,
        f'--target-env={target_env}',
        f'-fshader-stage={stage}',
        '-MD',
        '-MF',
        depfile,
        '-o',
        binary,
        shader,
    ], check=True)
    data = pathlib.Path(binary).read_bytes()
    if len(data) % 4:
        raise ValueError(f'Invalid SPIR-V size: {len(data)}')
    words = struct.unpack(f'<{len(data) // 4}I', data)
    with pathlib.Path(output).open('w', encoding='ascii', newline='\n') as stream:
        stream.write('#include <stdint.h>\n')
        stream.write(f'static const uint32_t {symbol}[] = {{\n')
        for offset in range(0, len(words), 8):
            stream.write('    ' + ', '.join(f'0x{word:08x}' for word in words[offset:offset + 8]) + ',\n')
        stream.write('};\n')
    pathlib.Path(binary).unlink()


if __name__ == '__main__':
    main()
