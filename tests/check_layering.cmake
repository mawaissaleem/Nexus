# Layering check: run as `cmake -DSRC=<source dir> -P check_layering.cmake`.
# Fails if a layer includes a header from a layer it may not depend on, if Qt is included outside ui/ and
# main.cpp, if an include climbs with `..`, or if src/ or include/nexus/ holds a directory no rule covers.
# Complements the per-layer libraries, which only catch calls that link.
cmake_minimum_required(VERSION 3.22)  # script mode needs it for IN_LIST (CMP0057)
set(ALLOWED_utils utils)
set(ALLOWED_core core utils)
set(ALLOWED_index index utils)
set(ALLOWED_providers providers core index utils)
set(ALLOWED_app app providers core index utils)

set(errors "")

# A new directory must be added to the rules above before it can pass.
set(KNOWN_LAYERS utils core index providers app ui)
foreach(root src include/nexus)
    file(GLOB entries LIST_DIRECTORIES true RELATIVE "${SRC}/${root}" "${SRC}/${root}/*")
    foreach(entry ${entries})
        if(IS_DIRECTORY "${SRC}/${root}/${entry}" AND NOT entry IN_LIST KNOWN_LAYERS)
            string(APPEND errors "\n  unknown layer directory: ${root}/${entry}")
        endif()
    endforeach()
endforeach()

foreach(layer utils core index providers app)
    file(GLOB_RECURSE files "${SRC}/src/${layer}/*" "${SRC}/include/nexus/${layer}/*")
    foreach(file ${files})
        file(STRINGS "${file}" includes REGEX "^[ \t]*#[ \t]*include")
        foreach(line ${includes})
            # relative includes would dodge the layer rules, so they are banned outright
            if(line MATCHES "[<\"/]\\.\\./")
                string(APPEND errors "\n  ${file}: relative ../ include: ${line}")
            endif()
            if(line MATCHES "[<\"]nexus/([a-z_]+)/")
                if(NOT CMAKE_MATCH_1 IN_LIST ALLOWED_${layer})
                    string(APPEND errors "\n  ${file}: ${layer} may not include nexus/${CMAKE_MATCH_1}: ${line}")
                endif()
            endif()
            if(line MATCHES "<Q[A-Za-z]*[/>]")
                string(APPEND errors "\n  ${file}: Qt include outside ui/: ${line}")
            endif()
        endforeach()
    endforeach()
endforeach()

if(errors)
    message(FATAL_ERROR "Layering violations:${errors}")
endif()
message(STATUS "Layering OK")
