"""Puts the built mod together in dist/ and checks that no folders or user name of the building PC are in it."""
import os, re, shutil, sys, zipfile, getpass
vr = os.path.dirname(os.path.dirname(os.path.abspath(__file__))); base = os.path.join(vr, 'dist'); out = os.path.join(base, 'FH2VR-mod'); os.makedirs(base, exist_ok=True)
L = {'FH2VR.exe': 'tmp/mod/FH2VR.exe', 'bin/FH2VR.dll': 'tmp/mod/bin/FH2VR.dll', 'settings.ini': 'package/settings.ini', 'README.txt': 'package/README.txt'}
for f in ('README.txt', 'MinHook.txt', 'OpenXR-SDK.txt', 'Refilewski-FH2VR.txt'): L['LICENSES/' + f] = 'package/LICENSES/' + f
data = {}
for k, v in L.items():
    b = open(os.path.join(vr, v), 'rb').read()
    if not k.endswith(('.exe', '.dll')): b = b.replace(b'\r\n', b'\n').replace(b'\n', b'\r\n')
    data[k] = b
bad = []
for k, b in data.items():
    low = b.lower()
    for s in (getpass.getuser(), 'c:\\users', 'c:/users', '.pdb', 'gamertag'):
        for enc in ('ascii', 'utf-16le'):
            if s.lower().encode(enc) in low: bad.append((k, s, enc))
    for m in re.finditer(rb'(?<![a-z])[a-z]:\\[a-z]', low): bad.append((k, 'absolute path', b[m.start():m.start() + 40]))
if bad: print('NOT PACKED:', *bad, sep='\n  '); sys.exit(1)
if os.path.isdir(out):   # only our own list is replaced; anything else there (logs, launcher.ini) must not end up in the zip and is reported
    for r, _, fs in os.walk(out):
        for f in fs:
            p = os.path.relpath(os.path.join(r, f), out).replace('\\', '/')
            if p not in data: print('note: left alone, not in the zip:', p)
z = zipfile.ZipFile(os.path.join(base, 'FH2VR-mod.zip'), 'w', zipfile.ZIP_DEFLATED)
for k, b in data.items():
    p = os.path.join(out, k); os.makedirs(os.path.dirname(p), exist_ok=True); open(p, 'wb').write(b); z.writestr('FH2VR-mod/' + k, b)
z.close(); print('packed', len(data), 'files')
