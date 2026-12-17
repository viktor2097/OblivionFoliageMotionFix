"""Shader edits for the inputs selected by rebuild.py."""
import re


def replace_once(s, old, new):
    if s.count(old) != 1:
        raise ValueError(f'Unexpected shader layout at {old}')
    return s.replace(old, new)


def wind(s, a):
    """Use the same arithmetic order for the current and previous wind sample UVs."""
    def refs(i):
        return [int(k) for k in re.findall(r'%(\d+)', a.get(i, ''))]

    pairs = []
    for i, expr in a.items():
        if 'sampleLevel.f32' not in expr or len(refs(i)) != 4:
            continue
        k = refs(i)[2] - 3
        if '1.000000e+00' not in a.get(k, '') or len(refs(k)) != 1:
            continue
        if any(len(refs(j)) != 2 or refs(j)[0] != j - 1 for j in range(k + 1, k + 4)):
            continue
        ops = [a[j].split()[0] for j in range(k, k + 4)]
        u, v, w, z = (refs(j)[-1] for j in range(k, k + 4))
        if ops == ['fadd', 'fsub', 'fsub', 'fadd']:
            row, x, phase, time, offset = 139, u, v, w, z
        elif ops == ['fadd', 'fadd', 'fsub', 'fsub']:
            row, x, phase, time, offset = 136, v, w, z, u
        else:
            continue
        if 'unary.f32(i32 22,' not in a[phase]:
            continue
        clock = [time] + refs(time) + [l for j in refs(time) for l in refs(j)]
        if any('cbufferLoadLegacy' in a[j] and a[j].endswith(f'i32 {row})') for j in clock):
            pairs.append((row, k, x, phase, time, offset))

    # Other variants already agree or use different wind math.
    if [p[0] for p in pairs] != [139, 136] * 3:
        return s
    for row, k, x, phase, time, offset in pairs:
        if row == 139:
            continue
        edits = [f'fadd fast float %{x}, 1.000000e+00',
                 f'fsub fast float %{k}, %{phase}',
                 f'fsub fast float %{k+1}, %{time}',
                 f'fadd fast float %{k+2}, %{offset}']
        for j, edit in enumerate(edits, k):
            s = replace_once(s, f'  %{j} = {a[j]}', f'  %{j} = {edit}')
    return s


def correct(s):
    a = {int(i): v.partition(';')[0].strip() for i, v in re.findall(r'^  %(\d+) = (.*)', s, re.M)}
    result = wind(s, a)
    if sum(u != v for u,v in zip(result.splitlines(), s.splitlines())) != 12:
        raise ValueError('Expected three previous-frame wind calculations')
    return result
