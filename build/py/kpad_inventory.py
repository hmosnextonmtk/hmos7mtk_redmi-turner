#!/usr/bin/env python3
"""b406 (WP13): static preinstall closure inventory (host side, read-only).

Counts what the image declares to preinstall against what actually ships in
stage_new/system/app, and compares with the OnePlus 13 reference numbers
(240 bundles / 581 modules, FEATURE_MATRIX §4).

Outputs out/kpad_inventory.json; prints a short summary.  This never installs,
never edits the image, and does not claim to restore isPreInstallApp metadata
(see FEATURE_MATRIX WP13 note).
"""
import json
import pathlib

ROOT = pathlib.Path(__file__).resolve().parents[1]
APP = ROOT / 'stage_new/system/app'
ETC = ROOT / 'stage_new/system/etc/app'
OUT = ROOT / 'out/kpad_inventory.json'
REF = {'bundles': 240, 'modules': 581}


def load(name):
    p = ETC / name
    if not p.exists():
        return []
    try:
        d = json.loads(p.read_text())
    except Exception:
        return []
    if isinstance(d, dict):
        for k in ('install_list', 'app_list', 'bundleList', 'list'):
            if isinstance(d.get(k), list):
                return d[k]
        return []
    return d if isinstance(d, list) else []


def bundle_names(entry):
    if isinstance(entry, str):
        return [entry.rstrip('/').split('/')[-1]]
    for k in ('bundleName', 'name', 'bundle', 'app_dir'):
        if isinstance(entry, dict) and entry.get(k):
            v = str(entry[k])
            if k == 'app_dir':
                return [v.rstrip('/').split('/')[-1]]
            return [v]
    return []


def main():
    install_list = load('install_list.json')
    shared = load('shared_bundles_install_list.json')
    services = load('app_service_fwk_install_list.json')
    declared = set()
    for lst in (install_list, shared, services):
        for e in lst:
            declared.update(bundle_names(e))

    haps, hsps, dirs, empty_dirs = [], [], [], []
    for d in sorted(APP.iterdir()):
        if not d.is_dir():
            continue
        dirs.append(d.name)
        files = list(d.iterdir())
        if not files:
            empty_dirs.append(d.name)
        for f in files:
            if f.suffix == '.hap':
                haps.append(f.stem)
            elif f.suffix == '.hsp':
                hsps.append(f.stem)

    shipped = set(dirs)
    shipped_names = set(haps) | set(hsps)
    missing = sorted(b for b in declared if b not in shipped)
    undeclared = sorted(s for s in shipped_names if s not in declared)
    modules = len(haps) + len(hsps)
    rep = {
        'b406': True,
        'declared_bundles': len(declared),
        'shipped_bundles': len(shipped),
        'ship_name_count': len(shipped_names),
        'hap_modules': len(haps),
        'hsp_modules': len(hsps),
        'modules_total': modules,
        'empty_dirs': empty_dirs,
        'missing_declared': missing,
        'undeclared_shipped': undeclared[:80],
        'reference': REF,
        'delta_vs_reference': {'bundles': len(shipped) - REF['bundles'],
                               'modules': modules - REF['modules']},
        'sources': ['system/etc/app/install_list.json',
                    'system/etc/app/shared_bundles_install_list.json',
                    'system/etc/app/app_service_fwk_install_list.json',
                    'system/app/**/*.hap|*.hsp'],
    }
    OUT.write_text(json.dumps(rep, indent=2) + '\n')
    print('inventory: declared=%d shipped=%d hap=%d hsp=%d modules=%d empty_dirs=%d missing=%d '
          'reference=%d/%d' % (rep['declared_bundles'], rep['shipped_bundles'], rep['hap_modules'],
                               rep['hsp_modules'], rep['modules_total'], len(empty_dirs),
                               len(missing), REF['bundles'], REF['modules']))
    print('wrote', OUT)


if __name__ == '__main__':
    main()
