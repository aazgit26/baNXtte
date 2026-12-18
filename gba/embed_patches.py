#!/usr/bin/env python3
"""Puts the widescreen patches (FullDex's own code, nothing of the games) into the program: a C++ header
with each game's IPS patch and the list of what a ROM must have left alone for it to fit (.safety).

  embed_patches.py PATCH_DIR OUT.h
"""
import os
import sys

# (In this order: a hack takes the first that fits it.)
GAMES = ['emerald', 'firered', 'firered11', 'leafgreen', 'leafgreen11',
         'ruby', 'ruby11', 'ruby10', 'sapphire', 'sapphire11', 'sapphire10', 'rubyde', 'sapphirede',
         'rubyfr', 'rubyes', 'rubyit', 'rubyjp', 'sapphirefr', 'sapphirees', 'sapphireit', 'sapphirejp',
         'emeraldfr', 'emeraldde', 'emeraldes', 'emeraldit', 'emeraldjp',
         'fireredfr', 'fireredde', 'fireredes', 'fireredit', 'leafgreenfr', 'leafgreende', 'leafgreenes', 'leafgreenit',
         # (Hacks with a patch of their own: CFRU hacks of FireRed 1.0, and Emerald hacks built from
         # their own source.)
         'radicalred', 'unbound', 'emeraldlegacy', 'inclement', 'monomyth', 'monomyth12', 'gen3evolved', 'imperium']

def main():
    src, out = sys.argv[1], sys.argv[2]
    parts = ['// Made by embed_patches.py from %s: do not edit.' % os.path.basename(src.rstrip('/')),
             '#pragma once', '#include <cstddef>', '',
             'struct WidePatch', '{', '    const char* name;', '    const unsigned char* ips;',
             '    size_t ipsSize;', '    const char* safety;', '};', '']
    for g in GAMES:
        data = open(os.path.join(src, g + '-wide.ips'), 'rb').read()
        if not (data.startswith(b'PATCH') and data.endswith(b'EOF')) and not (data.startswith(b'IPS32') and data.endswith(b'EEOF')):
            sys.exit('%s-wide.ips is not an IPS patch' % g)
        rows = [', '.join('0x%02X' % b for b in data[i:i + 16]) for i in range(0, len(data), 16)]
        parts.append('static const unsigned char k%sIps[] = {\n    %s,\n};' % (g.capitalize(), ',\n    '.join(rows)))
        safety = open(os.path.join(src, g + '-wide.safety')).read()
        lines = ''.join('    "%s\\n"\n' % l for l in safety.splitlines() if l.strip())
        parts.append('static const char k%sSafety[] =\n%s;' % (g.capitalize(), lines.rstrip('\n')))
        parts.append('')
    parts.append('static const WidePatch kWidePatches[] = {')
    for g in GAMES:
        parts.append('    { "%s", k%sIps, sizeof k%sIps, k%sSafety },' % (g, g.capitalize(), g.capitalize(), g.capitalize()))
    parts.append('};')
    tmp = out + '.tmp'
    with open(tmp, 'w') as f:
        f.write('\n'.join(parts) + '\n')
    os.replace(tmp, out)


if __name__ == '__main__':
    main()
