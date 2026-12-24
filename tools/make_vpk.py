"""Packs build/eboot.bin into AngryBirdsGo187.vpk (loader only, no game files)."""
import os, zipfile

os.chdir(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
files = [('build/eboot.bin', 'eboot.bin'), ('LICENSE', 'licenses/LICENSE.txt'),
         ('THIRD_PARTY_NOTICES.md', 'licenses/THIRD_PARTY_NOTICES.md')]
files += [(p, p) for p in ('sce_sys/param.sfo', 'sce_sys/icon0.png', 'sce_sys/livearea/contents/bg.png',
                           'sce_sys/livearea/contents/startup.png', 'sce_sys/livearea/contents/template.xml')]
for d, dst in (('screens', ''), ('licenses', 'licenses/')):
    files += [(d + '/' + n, dst + n) for n in sorted(os.listdir(d))]
with zipfile.ZipFile('AngryBirdsGo187.vpk', 'w', zipfile.ZIP_DEFLATED) as z:
    for src, dst in files:
        z.write(src, dst)
print('AngryBirdsGo187.vpk')
