# Runs Dear ImGui's binary_to_compressed_c (TOOL) on FONT and writes the C array named SYMBOL to OUTPUT.
execute_process(COMMAND ${TOOL} "${FONT}" "${SYMBOL}" OUTPUT_FILE "${OUTPUT}" RESULT_VARIABLE result)
if(NOT result EQUAL 0)
    message(FATAL_ERROR "binary_to_compressed_c failed on ${FONT}")
endif()
