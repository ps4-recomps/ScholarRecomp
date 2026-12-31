# Input Hashes

SHA-256 hashes of the owner's legally obtained PS4 packages and extracted binaries (`rom/` is read-only and git-ignored; [D2](decisions.md)).

## PS4 Packages (`CUSA01589`, Europe — Dark Souls II: Scholar of the First Sin)

| File | Size (bytes) | SHA-256 | Notes |
|---|---:|---|---|
| `PS4_Dark_Souls_II_Scholar_of_the_First_Sin_CUSA01589_01_Game_Full.pkg` | 11,409,948,672 | `6b67cfc0f8fbbb51566133431f9b70d6c8b5336877237a3f43c954e7f8c5a866` | Base (`APP_VER 01.00`, `VERSION 01.00`, `CATEGORY gd`, fake PKG) |
| `PS4_Dark_Souls_II_Scholar_of_the_First_Sin_CUSA01589_02_Patch_v1.02.pkg` | 70,057,984 | `c10859d9150274bf7bfb76a560be6100a5ccb34ef173cc018c8c44b0b87016b9` | Update (`APP_VER 01.02`, `VERSION 01.00`, `CATEGORY gp`, fake PKG) |

## Extracted PS4 Binaries

| File | Build | Size (bytes) | SHA-256 |
|---|---|---:|---|
| `eboot.bin` | `CUSA01589` 1.00 (base) | 37,561,856 | `2c7a903583e724268829c65c456db3ea48d3fdc8089eeb59c68716caf3806f4a` |
| `eboot.bin` | `CUSA01589` 1.02 (patch) | 37,568,912 | `e3253f2425ded964c9308911ae019157a4686a19a4ca984d7dca6a27380607ce` |
| `sce_module/libc.prx` | `CUSA01589` 1.00 | 934,754 | `4378b47f46f1d856824a6f971db1a0c3f41833b77f49d2fba9538f667a139166` |
| `sce_module/libSceFios2.prx` | `CUSA01589` 1.00 | 385,249 | `3b8eb4d5a5c5a7b381d8d0610077e6cd404c29695a686274802f6b2737f6bf22` |

## Lost Bastille invasion fixture (CUSA01589 1.02)

| Prepared input | SHA-256 |
|---|---|
| `ezstate/event_m10_16_00_00.esd` | `2330d9f031689e45a6570c6c24e79b23c41a4fab1f727dae4ce1d54284093c5f` |
| `menu/text/english/npcmenu.fmg` | `959a4dfb15814dfcfc33ee652023eb825a3c6dd277ab7313f2255e203c4727f5` |
| `regulation.bnd.dcx` | `1eff41e8b0ea4da10f65b9433bbd61ba04af271664077268a7760c4af1ee67a9` |
