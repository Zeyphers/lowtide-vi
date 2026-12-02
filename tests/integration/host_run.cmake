# El anfitrión ejecutando el título de prueba: lo carga, le da el control y el título
# pasa su propia autocomprobación dentro del proceso del anfitrión.
#
# En un procesador sin CLWB una de sus comprobaciones tiene que fallar, y solo esa,
# porque mira algo que el cargador cambia a propósito: scan.clwb busca una instrucción
# que el pase de instrucciones ha anulado. Con CLWB no se anula nada y pasan todas.
#
# Uso: cmake -DHOST=<lowtide> -DTITLE=<título de prueba> -DWORK=<carpeta> -P host_run.cmake

foreach(required HOST TITLE WORK)
    if(NOT DEFINED ${required})
        message(FATAL_ERROR "falta -D${required}=...")
    endif()
endforeach()

execute_process(
    COMMAND "${HOST}" run "${TITLE}" --local "${WORK}" --seconds 60
    RESULT_VARIABLE code
    OUTPUT_VARIABLE output
    ERROR_VARIABLE errors)

function(expect text)
    string(FIND "${output}" "${text}" at)
    if(at EQUAL -1)
        message(FATAL_ERROR "no aparece '${text}' en la salida:\n${output}\n${errors}")
    endif()
endfunction()

expect("arranca en")
# Si este procesador ya tiene CLWB (Ryzen Zen 2 y posteriores, Intel desde Ice Lake), el
# pase no reescribe nada y la comprobación pasa: el título termina bien.
#
# No se decide por el número de instrucciones reescritas: un procesador con CLWB pero sin
# otras instrucciones de consola (CLZERO, INSERTQ: p. ej. los Intel recientes) reescribe
# alguna aunque scan.clwb pase. Se decide por lo que el propio título informa de scan.clwb.
string(FIND "${output}" "FAIL scan.clwb" clwb_failed)
if(NOT clwb_failed EQUAL -1)
    expect("FIXTURE FAILED (1)")
    expect("FIXTURE FAILED (1)")
    set(expected_code 1)
else()
    if(NOT output MATCHES "\nok +scan\\.clwb")
        message(FATAL_ERROR "no pasa scan.clwb aunque no se ha reescrito nada:\n${output}\n${errors}")
    endif()
    expect("FIXTURE OK")
    set(expected_code 0)
endif()
expect("FIN: el juego ha pedido terminar (ExitProcess)")

string(REGEX MATCHALL "\nok +[a-z_.]+" passed "${output}")
list(LENGTH passed passed_count)
if(passed_count LESS 30)
    message(FATAL_ERROR "solo pasan ${passed_count} comprobaciones del título:\n${output}")
endif()
if(NOT code EQUAL expected_code)
    message(FATAL_ERROR "el anfitrión ha salido con ${code}; se esperaba el ${expected_code} del título\n${output}\n${errors}")
endif()
message(STATUS "el título de prueba se ejecuta dentro del anfitrión: ${passed_count} comprobaciones pasan")
