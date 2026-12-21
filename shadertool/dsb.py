"""Recognize the translator's terminal FP16 framebuffer multiply-add."""
import re


# Expand literal GLSL tokens and named regex slots, allowing horizontal space
# between tokens but never spanning two emitted statements.
def _line(template):
    tokens = re.findall(r'\{\w+\}|\w+(?:\.\d+)?|[^\s]', template)
    parts = []
    for token in tokens:
        if token.startswith('{') and len(token) > 1:
            name = token[1:-1]
            parts.append(f'(?P={name[:-1]})' if name.endswith('_') else rf'(?P<{name}>[A-Za-z_]\w*)')
        else:
            parts.append(re.escape(token) + (r'\b' if token[-1].isalnum() else ''))
    return r'[ \t]*' + r'[ \t]*'.join(parts) + r'[ \t]*'


def _unpack(name, lo, hi, lo_y=None, hi_y=None):
    return (f'vec4 {name} = vec4(unpackHalf2x16({lo}).x, unpackHalf2x16({lo_y or lo}).y, '
            f'unpackHalf2x16({hi}).x, unpackHalf2x16({hi_y or hi}).y);')


def _pack(word, expr, lo, hi, expr_hi=None):
    return f'{word} = packHalf2x16(vec2(({expr}).{lo}, ({expr_hi or expr}).{hi}));'


_FB = _line('layout(input_attachment_index = 0, set = 1, binding = 32) uniform subpassInput fb_in;')
_OUT = _line('layout(location = 0) out vec4 outColor;')
_MAIN = _line('void main() {')
_ZERO = _line('uint O0 = 0u, O1 = 0u;')
_LOAD = [_line(_pack(word, 'subpassLoad(fb_in)', *lanes)) for word, lanes in [('O0', 'xy'), ('O1', 'zw')]]
_FMA = 'fma({y_}, {d_}, {x_})'
_ALPHA = '|'.join(_line(
    f'{{second_}} = ({{second_}} & 0xFFFFu) | ({pack}(vec2(0.0, unpackHalf2x16(O1).y)) & 0xFFFF0000u);'
) for pack in ('packHalf2x16', 'vpckPackHalf'))
_TAIL = re.compile('^' + '\n'.join([
    _line(_unpack('{d}', 'O0', 'O1')),
    _line(_unpack('{x}', '{lo}', '{hi}', '{lo_}', '{hi_}')),
    _line(_pack('{first}', 'fma({y}, {d_}, {x_})', 'x', 'y', _FMA)),
    _line(_pack('{second}', _FMA, 'z', 'w')),
]) + '\n(?P<alpha>(?:' + _ALPHA + ')\n)?' + '\n'.join([
    _line('vec2 {copy} = vec2(uintBitsToFloat({first_}), uintBitsToFloat({second_}));'),
    _line('O0 = floatBitsToUint({copy_}.x);'),
    _line('O1 = floatBitsToUint({copy_}.y);'),
    _line(_unpack('{color}', 'O0', 'O1')),
    _line('outColor = {color_};'),
    _line('}'),
]), re.MULTILINE)
_CONTROL = re.compile(r'\b(?:if|else|switch|for|while|do|return|break|continue|discard)\b')
_COMMENT = re.compile(r'//[^\n]*|/\*[\s\S]*?\*/')


def _code(src):
    return _COMMENT.sub(lambda m: ' ' + '\n' * m[0].count('\n'), src)


def make_variant(src: str, reflection: dict) -> str | None:
    if (reflection.get('stage') != 'fragment' or reflection.get('fb_fetch') is not True
            or reflection.get('discard') or reflection.get('depth_write')):
        return None
    lines = src.splitlines()
    matches = [[i for i, line in enumerate(lines) if re.fullmatch(pattern, line)]
               for pattern in (_FB, _OUT, _MAIN, _ZERO, *_LOAD)]
    if any(len(group) != 1 for group in matches):
        return None
    fb, out, main, zero, load0, load1 = (group[0] for group in matches)
    if not (max(fb, out) < main < zero < load0 < load1):
        return None
    body = '\n'.join(lines[main + 1:]).rstrip()
    tail = _TAIL.search(body)
    if not tail or tail.end() != len(body):
        return None
    d, x, y, lo, hi, first, second, copy, color = tail.group(
        'd', 'x', 'y', 'lo', 'hi', 'first', 'second', 'copy', 'color')
    locals_ = {d, x, y, copy, color}
    words = {lo, hi, first, second}
    if (len(locals_) != 5 or lo == hi or first == second or locals_ & words
            or (locals_ | words) & {'O0', 'O1', 'outColor', 'outFactor'}):
        return None
    start = main + 1 + body.count('\n', 0, tail.start())
    if load1 >= start:
        return None
    prefix = _code('\n'.join(line for i, line in enumerate(lines[main + 1:start], main + 1)
                             if i not in (zero, load0, load1)))
    header = _code('\n'.join(line for i, line in enumerate(lines[:main]) if i not in (fb, out)))
    if ('#' in prefix or _CONTROL.search(prefix)
            or re.search(r'\b(?:fb_in|subpassLoad|O0|O1|outColor|outFactor)\b', header + '\n' + prefix)
            or re.search(rf'\b(?:{d}|{x}|{copy}|{color})\b', prefix)
            or len(re.findall(rf'\b{y}\b', prefix)) != 1):
        return None
    decl = re.search(rf'(?m)^[ \t]*vec4[ \t]+{y}[ \t]*=', prefix)
    if not decl or prefix.count('{') != prefix.count('}') or prefix.count('{', 0, decl.start()) != prefix.count('}', 0, decl.start()):
        return None

    kept = [line for i, line in enumerate(lines[:start]) if i not in (fb, load0, load1)]
    kept[out - (fb < out)] = ('layout(location = 0, index = 0) out vec4 outColor;\n'
                             'layout(location = 0, index = 1) out vec4 outFactor;')
    kept.append(lines[start + 1])  # preserve the exact X declaration
    if tail['alpha'] is not None:
        x, y = f'vec4({x}.rgb, 0.0)', f'vec4({y}.rgb, 1.0)'
    return '\n'.join([*kept, f'    outColor = {x};', f'    outFactor = {y};', '}']) + '\n'
