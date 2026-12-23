#!/bin/bash
# build.sh [edk2 tree]: builds NtLdrArm.efi out of tree (the edk2 checkout is only read)
cd "$(dirname "$0")"; EDK=${1:-$HOME/exynos5/uefi/edk2}
export WORKSPACE=$PWD PACKAGES_PATH=$PWD:$EDK GCC5_ARM_PREFIX=arm-none-eabi- PYTHON_COMMAND=python3 EDK_TOOLS_PATH=$EDK/BaseTools CONF_PATH=$PWD/Conf
mkdir -p Conf; set --; source $EDK/edksetup.sh >/dev/null 2>&1
build -a ARM -t GCC5 -p NtLdrPkg/NtLdrArm.dsc -b RELEASE -n 4 && cp Build/NtLdrArm/RELEASE_GCC5/ARM/NtLdrArm.efi .
