"""
Pre-build script for [env:native]: statically links the C++/GCC runtime into
the test binary.

build_flags alone doesn't cover this — PlatformIO's native platform applies
build_flags to the compile step (CCFLAGS) but not to the final link step,
which here runs as a bare `g++ -o program.exe <objects> -L...` with no
LINKFLAGS at all. Without -static-libstdc++/-static-libgcc, the test binary
depends on whichever libstdc++-6.dll/libgcc_s_seh-1.dll happen to be on PATH
at run time; a mismatched or missing one makes it fail to load (Windows
STATUS_ENTRYPOINT_NOT_FOUND, exit code 3221225785) rather than fail to build,
which is what test_accel/test_espnow_link/test_espnow_sync/test_gateway_store/
test_storage/test_sync/test_wifi_config were doing.
"""

Import("env")

env.Append(LINKFLAGS=["-static-libstdc++", "-static-libgcc"])
