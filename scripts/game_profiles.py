"""Per-title facts for Dark Souls II: Scholar of the First Sin (CUSA01589), keyed by TITLE_ID in sce_sys/param.sfo.

A version's layers are its packages, the base first and then the updates applied over it; the last layer's param.sfo
is the finished game's. launcher/game_profile.cpp mirrors these values, and tests/launcher_tests.cpp checks agreement.
"""
from pathlib import Path

from ps4_module import parse_sfo

PROFILES = {
    'CUSA01589': {
        'name': 'Dark Souls II: Scholar of the First Sin',
        'region': 'Europe',
        'content_id': 'EP0700-CUSA01589_00-DARKSOULS2000003',
        'versions': {
            '1.02': {
                'layers': (
                    {'app_ver': '01.00', 'sfo_version': '01.00', 'update': False},
                    {'app_ver': '01.02', 'sfo_version': '01.00', 'update': True},
                ),
                'eboot_sha256': 'e3253f2425ded964c9308911ae019157a4686a19a4ca984d7dca6a27380607ce',
                'folder': 'CUSA01589-1.02', 'regional_archive': None, 'extra_files': (),
            },
            '1.00': {
                'layers': (
                    {'app_ver': '01.00', 'sfo_version': '01.00', 'update': False},
                ),
                'eboot_sha256': '2c7a903583e724268829c65c456db3ea48d3fdc8089eeb59c68716caf3806f4a',
                'folder': 'CUSA01589-1.00', 'regional_archive': None, 'extra_files': (),
            },
        },
        'entry': 'eboot.bin',
        'extra_executables': (),
        'modules': ('libc.prx', 'libSceFios2.prx'),
        'core_patterns': ('eboot.bin', 'sce_module/*', 'sce_sys/*', '*.plt'),
    },
}


def title_id(game):
    """TITLE_ID of a game folder, or None."""
    try:
        return parse_sfo((Path(game) / 'sce_sys' / 'param.sfo').read_bytes()).get('TITLE_ID')
    except (OSError, ValueError, KeyError):
        return None


def profile(game_or_title):
    """The profile for a TITLE_ID or a game folder, or None for an unknown title."""
    key = str(game_or_title)
    if key not in PROFILES:
        key = title_id(game_or_title) or ''
    return PROFILES.get(key)


def finished_layer(build):
    """The layer whose param.sfo the installed game has."""
    return build['layers'][-1]


def layer_identity(title, layer):
    """(TITLE_ID, APP_VER, VERSION, is an update) of the package a layer is."""
    return title, layer['app_ver'], layer['sfo_version'], layer['update']


def package_identity(info):
    """The identity of a package, as layer_identity() names it, or None when it is not a package of a supported title."""
    sfo = info['param_sfo']
    found = PROFILES.get(sfo.get('TITLE_ID', ''))
    if not found or sfo.get('CONTENT_ID') != found['content_id']:
        return None
    return sfo['TITLE_ID'], sfo.get('APP_VER'), sfo.get('VERSION'), sfo.get('CATEGORY') == 'gp'


def finishing_version(title, identity):
    """The version of `title` whose finished game is the package with this identity, or None."""
    for version, build in PROFILES[title]['versions'].items():
        if layer_identity(title, finished_layer(build)) == identity:
            return version
    return None


def version_of(game):
    """The profile version whose finished param.sfo matches the game folder, or None."""
    try:
        sfo = parse_sfo((Path(game) / 'sce_sys' / 'param.sfo').read_bytes())
    except (OSError, ValueError):
        return None
    found = PROFILES.get(sfo.get('TITLE_ID', ''))
    if not found:
        return None
    return next((v for v, build in found['versions'].items()
                 if (finished_layer(build)['app_ver'], finished_layer(build)['sfo_version'])
                 == (sfo.get('APP_VER'), sfo.get('VERSION'))), None)


def package_layer(info):
    """(TITLE_ID, profile version, layer index) of the package of a supported build's finished game, or None.

    `info` is what scripts/pkg_info.py reads. The index is the package's place in the build's layers.
    """
    identity = package_identity(info)
    if identity is None:
        return None
    version = finishing_version(identity[0], identity)
    if version is None:
        return None
    return identity[0], version, len(PROFILES[identity[0]]['versions'][version]['layers']) - 1
