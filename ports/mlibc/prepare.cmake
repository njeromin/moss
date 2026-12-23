# Add this port to a checkout of mlibc, in the current directory. The sysdeps are linked
# rather than copied, so that changes to them are built without doing this again.
execute_process(COMMAND git checkout --quiet -- . COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND git apply "${CMAKE_CURRENT_LIST_DIR}/mlibc.patch"
    COMMAND_ERROR_IS_FATAL ANY)
file(CREATE_LINK "${CMAKE_CURRENT_LIST_DIR}/sysdeps" sysdeps/os SYMBOLIC)
# Types and constants are those of Linux, which ported programs expect most.
file(MAKE_DIRECTORY abis/os)
file(CREATE_LINK ../linux abis/os/abi-bits SYMBOLIC)
