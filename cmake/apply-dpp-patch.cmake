if(NOT DEFINED DPP_SOURCE_DIR OR NOT DEFINED DPP_PATCH_FILE)
  message(FATAL_ERROR "DPP_SOURCE_DIR and DPP_PATCH_FILE are required")
endif()

execute_process(
  COMMAND git apply --check --unidiff-zero "${DPP_PATCH_FILE}"
  WORKING_DIRECTORY "${DPP_SOURCE_DIR}"
  RESULT_VARIABLE patch_check_result
  ERROR_VARIABLE patch_check_error
)

if(patch_check_result EQUAL 0)
  execute_process(
    COMMAND git apply --unidiff-zero "${DPP_PATCH_FILE}"
    WORKING_DIRECTORY "${DPP_SOURCE_DIR}"
    RESULT_VARIABLE patch_result
    ERROR_VARIABLE patch_error
  )
  if(NOT patch_result EQUAL 0)
    message(FATAL_ERROR "Failed to apply DPP voice lifetime patch: ${patch_error}")
  endif()
  return()
endif()

execute_process(
  COMMAND git apply --reverse --check --unidiff-zero "${DPP_PATCH_FILE}"
  WORKING_DIRECTORY "${DPP_SOURCE_DIR}"
  RESULT_VARIABLE reverse_check_result
)
if(NOT reverse_check_result EQUAL 0)
  message(FATAL_ERROR "DPP voice lifetime patch does not apply: ${patch_check_error}")
endif()
