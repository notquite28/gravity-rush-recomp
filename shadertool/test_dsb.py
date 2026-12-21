import unittest

from dsb import make_variant

REFLECTION = dict(stage='fragment', fb_fetch=True, discard=False, depth_write=False)
PACK_COPY = '    vec2 C = vec2(uintBitsToFloat(P0), uintBitsToFloat(P1));'
ALPHA = '    P1 = (P1 & 0xFFFFu) | (packHalf2x16(vec2(0.0, unpackHalf2x16(O1).y)) & 0xFFFF0000u);\n'
SOURCE = '''#version 450
layout(input_attachment_index = 0, set = 1, binding = 32) uniform subpassInput fb_in;
layout(location = 0) out vec4 outColor;
float helper(float a) { if (a > 0.0) return a; return 0.0; }
void main() {
    uint P0 = 0u, P1 = 0u;
    uint O0 = 0u, O1 = 0u;
    O0 = packHalf2x16(vec2((subpassLoad(fb_in)).x, (subpassLoad(fb_in)).y));
    O1 = packHalf2x16(vec2((subpassLoad(fb_in)).z, (subpassLoad(fb_in)).w));
    { vec4 q0 = vec4(helper(0.5), 0.125, 1.0, 0.25);
      P0 = packHalf2x16(q0.xy);
      P1 = packHalf2x16(q0.zw);
    }
    vec4 Y = vec4(0.5, 0.25, 0.5, 0.25);
    vec4 D = vec4(unpackHalf2x16(O0).x, unpackHalf2x16(O0).y, unpackHalf2x16(O1).x, unpackHalf2x16(O1).y);
    vec4 X = vec4(unpackHalf2x16(P0).x, unpackHalf2x16(P0).y, unpackHalf2x16(P1).x, unpackHalf2x16(P1).y);
    P0 = packHalf2x16(vec2((fma(Y, D, X)).x, (fma(Y, D, X)).y));
    P1 = packHalf2x16(vec2((fma(Y, D, X)).z, (fma(Y, D, X)).w));
''' + PACK_COPY + '''
    O0 = floatBitsToUint(C.x);
    O1 = floatBitsToUint(C.y);
    vec4 F = vec4(unpackHalf2x16(O0).x, unpackHalf2x16(O0).y, unpackHalf2x16(O1).x, unpackHalf2x16(O1).y);
    outColor = F;
}
'''


class DualSourceTest(unittest.TestCase):
    def test_coefficients(self):
        for alpha in ('', ALPHA, ALPHA.replace('packHalf2x16(vec2', 'vpckPackHalf(vec2')):
            with self.subTest(alpha=alpha.strip()):
                src = SOURCE.replace(PACK_COPY, alpha + PACK_COPY)
                result = make_variant(src, REFLECTION)
                self.assertIn('layout(location = 0, index = 0) out vec4 outColor;', result)
                self.assertIn('layout(location = 0, index = 1) out vec4 outFactor;', result)
                self.assertIn('float helper(float a) { if (a > 0.0) return a; return 0.0; }', result)
                self.assertIn('vec4 X = vec4(unpackHalf2x16(P0).x', result)
                self.assertNotIn('subpassLoad', result)
                self.assertNotIn('fma(', result)
                self.assertTrue(result.endswith('    outColor = vec4(X.rgb, 0.0);\n    outFactor = vec4(Y.rgb, 1.0);\n}\n'
                                                if alpha else '    outColor = X;\n    outFactor = Y;\n}\n'))

    def test_rejects_changed_shape(self):
        for source, replacement in [
            ('vec4 D =', 'P0 = O1;\n    vec4 D ='),
            ('vec4 D =', 'P0 = packHalf2x16(2.0 * unpackHalf2x16(O0));\n    vec4 D ='),
            ('vec4 D =', 'if (O0 != 0u) P0 = 0u;\n    vec4 D ='),
            ('vec4 D =', 'if (P0 != 0u) return;\n    vec4 D ='),
            ('vec4 D =', 'Y.x = 1.0;\n    vec4 D ='),
            ('vec4 D =', '{ vec4 Y = vec4(0.0); }\n    vec4 D ='),
            ('fma(Y, D, X)).z', 'fma(X, D, Y)).z'),
            ('fma(Y, D, X)).z', 'fma(Y, D, X)).w'),
            ('uintBitsToFloat(P0), uintBitsToFloat(P1)', 'uintBitsToFloat(P1), uintBitsToFloat(P0)'),
            ('outColor = F;', 'outColor = F;\n    outColor.a = 0.0;'),
            ('unpackHalf2x16(O0).x, unpackHalf2x16(O0).y', 'unpackHalf2x16(O0).y, unpackHalf2x16(O0).x'),
        ]:
            with self.subTest(replacement=replacement):
                self.assertIsNone(make_variant(SOURCE.replace(source, replacement, 1), REFLECTION))

    def test_reflection_gates(self):
        for flags in (dict(stage='vertex'), dict(fb_fetch=False), dict(fb_fetch=1),
                      dict(depth_write=True), dict(discard=True)):
            with self.subTest(flags=flags):
                self.assertIsNone(make_variant(SOURCE, dict(REFLECTION, **flags)))
