#----------------------------- User configuration -----------------------------

# Common settings
#------------------------

# Load as rtld for single-NSO system applets like qlaunch (0100000000001000).
LOAD_KIND := AsRtld

# Target Program ID: qlaunch (HOME Menu)
PROGRAM_ID := 0100000000001000

# Optional path to copy the final ELF to, for convenience.
ELF_EXTRACT :=

# Python command to use. Must be Python 3.4+.
PYTHON := python3

# JSON to use to make .npdm
NPDM_JSON := qlaunch.json

# Additional C/C++ flags to use.
C_FLAGS :=
CXX_FLAGS :=

# AsRtld settings
#------------------------
MOUNT_PATH := /mnt/k
