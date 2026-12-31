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

## Additional Virtual Invaders inputs (CUSA01589 1.02)

The regulation, English names and Bastille event are listed above.

| Prepared input | SHA-256 |
|---|---|
| `ezstate/event_m10_10_00_00.esd` | `fdb0045e9edf9c982012adb0ceef9660c1cb34d73980ae368d6b3caf3f7d12b0` |
| `param/generatorparam_m10_10_00_00.param` | `f2849382d86a33c9c9b5785409803c31342227e576c9ad63f72bf771f627c03b` |
| `param/generatorlocation_m10_10_00_00.param` | `291a343d01f921531def29c496e6fecf8633bf1c2543b6d9dca30252bebc6d28` |
| `param/generatorregistparam_m10_10_00_00.param` | `61fe78ce3d39b41b3d753db01fd555ef1f124b004710694acc84490e39c58f97` |
| `ezstate/event_m10_14_00_00.esd` | `3dcf15b3f7c393112028957a2e2d05a7c30784f681d9765f9b764c98292cc743` |
| `param/generatorparam_m10_14_00_00.param` | `bcad8e841e1179c5d9e7b36bb288c8ddfdd4656037b1fa91b600777e7fb7bb40` |
| `param/generatorlocation_m10_14_00_00.param` | `4b4cab961db277aa70cebe7173fbb083febda1cd28bedc50f0faa26255504e9f` |
| `param/generatorregistparam_m10_14_00_00.param` | `d2c11a2f802570ed860000d49338629d0ea88028c192894231cc3e812e8ac1ef` |
| `param/generatorparam_m10_16_00_00.param` | `d34e3bec0f580710d80d2ae2e8f5fb0cc2a0aa9a2ebcf3e8a0886afc08292216` |
| `param/generatorlocation_m10_16_00_00.param` | `79cd14cc90c1f23ba39d42416a6470d1b63c008f5bb85a6c050a4ad4b8bfba69` |
| `param/generatorregistparam_m10_16_00_00.param` | `4fd1f7c64d2111aab70372d2130cc84272a359ab7af5f684486f8ec7a56e48b4` |
| `ezstate/event_m10_17_00_00.esd` | `33384491bf9af9d313a8b9c5d7b097d8efe0c687574ba5c4849e5de9c49063c8` |
| `param/generatorparam_m10_17_00_00.param` | `18a6f45ad93d8f66bbd308c2a5815c28fa347d134e68d463cd5fec37c415e1a2` |
| `param/generatorlocation_m10_17_00_00.param` | `066f8174c34139be61df110b3d2b95caa55ce44826ab321b068c15c20e5a5bd7` |
| `param/generatorregistparam_m10_17_00_00.param` | `c9595de60fe59a36241874eb2caa6e201bc1da71d4af9e4f117829803061ff5c` |
| `ezstate/event_m10_19_00_00.esd` | `24c87e7157d2df46d95983b59dd7ff658dd92f2d42355a046566a69b725caab0` |
| `param/generatorparam_m10_19_00_00.param` | `2ede85e4f1f98f68fe8e3c8ec298c1287a685b0489731dad6f6f60d25d191ae8` |
| `param/generatorlocation_m10_19_00_00.param` | `686df4f23ec499a7a4e43716dc4dc223478d4b6d99e0ba2c74fd0ed020144281` |
| `param/generatorregistparam_m10_19_00_00.param` | `585b696c8b179e0fbab8369ca7c9d95c9975b9ec7e2414c72266af033e468cdb` |
| `ezstate/event_m10_23_00_00.esd` | `4d5c0056353433a666c439c863cf5a048f5a0d642f06167c5a215848a8a09812` |
| `param/generatorparam_m10_23_00_00.param` | `faf4ba8fa792112c4302c4c1b1c086cf29765d4a119ebd178e6ae2e7c8aef215` |
| `param/generatorlocation_m10_23_00_00.param` | `7143cd7f0a42721fb180dd454383bb83711a3d6e7b4542b89246c19860fddce1` |
| `param/generatorregistparam_m10_23_00_00.param` | `e0cd3b351bfb694d78d5ddda991d70f0fd5f067ff954e62121ec1bb6ba8a2074` |
| `ezstate/event_m10_25_00_00.esd` | `a4cad440fff0094f75ffe3be0212ef2c34335294385dd00268681ace547b31b5` |
| `param/generatorparam_m10_25_00_00.param` | `6cc8f377cc5b7ae5e9971446341fb81db9fb2cdd5178945ce1342a86adfe907b` |
| `param/generatorlocation_m10_25_00_00.param` | `48db7bb51ed8863e807763c296c060c3a7787b28213243de7865db446596ef00` |
| `param/generatorregistparam_m10_25_00_00.param` | `750b2bc14f3f510a5fd44a41c4d51d59fbb0c23802bbd32e8c7c47357d7b147b` |
| `ezstate/event_m10_27_00_00.esd` | `09818d00eafa04ea8fe6fa2441db14849211f9b53d4c3f2c12798c205ceb5692` |
| `param/generatorparam_m10_27_00_00.param` | `d3036ddbcb0ed33bfc25b5e9b071ae9e42ff2d2fb3f5bbba160f851bade72478` |
| `param/generatorlocation_m10_27_00_00.param` | `c98bd11fc21c9f8ecca370b8a1aa6f5cf442fab0cc97acb76b065f805e526389` |
| `param/generatorregistparam_m10_27_00_00.param` | `8b45fe754254666f95284e377fb11f5c431a9a6c092dc8ac883057d77ac7f2d6` |
| `ezstate/event_m10_32_00_00.esd` | `f7483ddcec8c88c914190f9477b883f86ef736f0a890683586245a22a9e18022` |
| `param/generatorparam_m10_32_00_00.param` | `8c64ac916ed00468838f3202592a6fe3833b467b94dad68a510083e74d1bda40` |
| `param/generatorlocation_m10_32_00_00.param` | `08ff763f65132f426f9f8459f7b137c7f8c3bf5cc00201020f1404a5a6515189` |
| `param/generatorregistparam_m10_32_00_00.param` | `27daf1cc72949bee616c877001378e03bbb49b6bdee87bba2453970aec18c79e` |
| `ezstate/event_m20_11_00_00.esd` | `d7f442852bb9ee2e25dac0559c2dff9b18960af35d48877f2f3eeca578a17e23` |
| `param/generatorparam_m20_11_00_00.param` | `54d128ebf08b12ccbf013b18cf2596e871899e1b1e3f437377aeebb43e2cb05e` |
| `param/generatorlocation_m20_11_00_00.param` | `5a3fd799bda2140346a6a4bd1f6915b344ce7c5c0cd01f789f7ac53f593c6b05` |
| `param/generatorregistparam_m20_11_00_00.param` | `bffc49213c3c897a14e7918a1d7f808bf62f5ecf9666c60603f46b9d16106e02` |
| `ezstate/event_m20_21_00_00.esd` | `71c514b500fa334e03fe0cbe7ada3c3888f3c1dc7da72ca731854a2155d41b8c` |
| `param/generatorparam_m20_21_00_00.param` | `833b6874dbb9cc269de386779ec64f95a70b9d8995dbda68ed47d9116e108b04` |
| `param/generatorlocation_m20_21_00_00.param` | `2bb905e8d364cb0476ed1c9c708f277eb09266978ad3d786c6b76772e880767c` |
| `param/generatorregistparam_m20_21_00_00.param` | `3360114833d884dd5674553796e29115267ad8405fa635a0ad1c651ea12fac8b` |
| `ezstate/event_m20_24_00_00.esd` | `c3c1a52287d01583561197a7e5eefcd375f66c40d177de3dd30fa3abb3c409dc` |
| `param/generatorparam_m20_24_00_00.param` | `1bdacc0152fdf5b1f29e31a91e6272a69f30ae4150d9cc3baaf0264e879a89dd` |
| `param/generatorlocation_m20_24_00_00.param` | `e2732150ae1261d0a4c4c5636747d448e151fba0d126e70efbb05bbf45c3b5de` |
| `param/generatorregistparam_m20_24_00_00.param` | `2503de125c418eda7a11b4a758a09ea777f0fb4327d1a5de59f4aa7455716c0d` |
| `ezstate/event_m50_35_00_00.esd` | `c816a57b16cd57796c1b482324352417652941deae199a74e8c6ae4f944f5e64` |
| `param/generatorparam_m50_35_00_00.param` | `833e18746bc668468aafc95149d7e4de2b208d2e95cb83fe991673befcdbf400` |
| `param/generatorlocation_m50_35_00_00.param` | `0ce2a8b34cc6afbc447e8a3019e883b2e8e1817f375e591a1c7320f1fa2ee8cf` |
| `param/generatorregistparam_m50_35_00_00.param` | `b77c5fedd6d1a693816763895fdfd1f6405d2790fab8a760cc10df7fe5a73e1a` |
| `ezstate/event_m50_36_00_00.esd` | `33293762087880912a59af57cd55ee9f37daf4985e3d9969f1a082ec5380bfb5` |
| `param/generatorparam_m50_36_00_00.param` | `770c7ddd57d0536be6291e6ac958af99695a787a1c47aae0f24be1101d408790` |
| `param/generatorlocation_m50_36_00_00.param` | `89467a63d29a37e34ed00534b9baf4b5375889f0342bca444d2ccd9c65ee9a4c` |
| `param/generatorregistparam_m50_36_00_00.param` | `84ef60f1f8b3c00ee76186a589cada89c5ab2fce67b6a4f656fcd06baa43985c` |
| `ezstate/event_m50_37_00_00.esd` | `5f244c13514178efdca58adfc242fe6155716f9e8a74c379457b07242a55b686` |
| `param/generatorparam_m50_37_00_00.param` | `b952889e952f124e198db755ae5b7f25f560e549c9d5256697cb1f9ba1272e87` |
| `param/generatorlocation_m50_37_00_00.param` | `2d1faed110dcd2638c1e8615cb73f68cf6f7193bc36cdf22132b520bea19b897` |
| `param/generatorregistparam_m50_37_00_00.param` | `1e8f1f7f8c6085bbbe0da6eb847c3fde849ff1cdf688de8047b5b01e58b45312` |
| `menu/text/chinese/npcmenu.fmg` | `443a6b427b080138e8aa1af90ace699363f2d8016bf7c29c0384fbbf7d69d10c` |
| `menu/text/french/npcmenu.fmg` | `47def4b900ff831901e723fc09a93aca884e1e1ba72f54e131ad716ecb0fe07a` |
| `menu/text/germany/npcmenu.fmg` | `9df85c287d1dc3545f24aa3d1f72b68d6ae8fb8050d19067edcbddb2cb2b241f` |
| `menu/text/italian/npcmenu.fmg` | `0d4edf82c0ed37a68bc22181a0324820c794816054549769674f67ddb81ad540` |
| `menu/text/japanese/npcmenu.fmg` | `2a407e3ba3ffe09e688c875de8ddc948d290ef11e25f76d3ccae0ca97627d208` |
| `menu/text/korean/npcmenu.fmg` | `8ab554d01816592a8c5087e7de32b3970c3bfa3c7effe2eefeec2b19045d38c1` |
| `menu/text/neutralspanish/npcmenu.fmg` | `b62a848eb94870c9e45796e47241d87599ee28ac1d5d9f868ef1e6528598d470` |
| `menu/text/polish/npcmenu.fmg` | `8a973d8b6227afeaf6a7653d50404e22b1e654887d16dc0f7a64fe1d8c1e4486` |
| `menu/text/portuguese/npcmenu.fmg` | `d242ddc099f1eae43a83e021c8572294a2c48ff907a0ce3c3e495ac876bb0a0a` |
| `menu/text/russian/npcmenu.fmg` | `89721ee2d47fcad4f1d4f8bb31f8edb85805304b69c84231c7cb6a5a7cc42318` |
| `menu/text/spanish/npcmenu.fmg` | `119f94c173d492d8e8c61a89e3dd790327913856707e49d4b5b956a250af1839` |

## Friendly sign anchor inventory (CUSA01589 1.02)

SHA-256 of the 56-file input manifest for `tools/summon_anchors.py` is `8b305f1650aa4e12eb65775269cf395a8e1d805a59c7192431b3cbf4b73dd013`. For each of the 28 map names M matching `m??_??_00_00`, include `map/M/M.msb` and `param/mapobjectinstanceparam_M.param`. Sort by relative path, then concatenate the lowercase SHA-256, two spaces, the forward-slash path and LF for each file. The regulation hash is listed above.
