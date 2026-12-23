# Applies PATCH in the current directory; does nothing if it is already applied.
execute_process(COMMAND git apply --reverse --check ${PATCH} RESULT_VARIABLE applied OUTPUT_QUIET ERROR_QUIET)
if(applied EQUAL 0)
    return()
endif()
execute_process(COMMAND git apply ${PATCH} RESULT_VARIABLE failed)
if(failed)
    message(FATAL_ERROR "could not apply ${PATCH}")
endif()
