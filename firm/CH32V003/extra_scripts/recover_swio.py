Import("env")

import os

# J4M6実機ではUSART1有効化後、Pin8(PD1/PD4/PD5 bonding)がSWIOとして使えなくなる(main.cの
# RestoreSwdConfig()コメント、SETUP.md 5節・12.8節参照)。`wlink erase --method power-off`が
# WCH-LinkUtilityの"Clear All Code Flash-By Power Off"相当の復旧手段として実機検証済みなので
# (SETUP.md 12.8節・12.9節)、`pio run -e genericCH32V003J4M6 -t recover_swio`で呼べるようにする。
platform = env.PioPlatform()
wlink_path = os.path.join(platform.get_package_dir("tool-wlink") or "", "wlink")

env.AddPlatformTarget(
    "recover_swio",
    None,
    env.VerboseAction(
        '"%s" erase --method power-off --chip CH32V003' % wlink_path,
        "Recovering SWD/SWIO access via wlink power-off erase",
    ),
    "Recover SWIO (wlink power-off erase)",
)
