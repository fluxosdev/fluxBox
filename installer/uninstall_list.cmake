# Writes the NSIS commands that remove exactly the files in STAGE.
file(GLOB_RECURSE entries LIST_DIRECTORIES true RELATIVE ${STAGE} ${STAGE}/*)
list(SORT entries ORDER DESCENDING)  # contents before their folder
set(script "")
foreach(entry IN LISTS entries)
    string(REPLACE "/" "\\" path "${entry}")
    if(IS_DIRECTORY "${STAGE}/${entry}")
        string(APPEND script "RMDir \"$INSTDIR\\${path}\"\n")
    else()
        string(APPEND script "Delete \"$INSTDIR\\${path}\"\n")
    endif()
endforeach()
file(WRITE ${OUTPUT} "${script}")
