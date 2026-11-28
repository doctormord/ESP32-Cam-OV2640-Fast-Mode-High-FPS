# PlatformIO pre-script: map the builder's home/package directories out of __FILE__ strings,
# so release binaries don't contain local paths (e.g. the Windows user name).
import os
Import("env")  # noqa: F821
dirs = {env.subst("$PROJECT_PACKAGES_DIR"), env.subst("$PROJECT_CORE_DIR"), os.path.expanduser("~")}  # noqa: F821
flags = []
for d in sorted(dirs, key=len, reverse=True):
    for v in {d, d.replace("\\", "/")}:
        flags.append(f"-fmacro-prefix-map={v}=~")
env.Append(CCFLAGS=flags)  # noqa: F821
