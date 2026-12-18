# Cuts the scene functions out of niri's shader (from "---- generated pictures" up to luma3) into
# scene-glsl.h as one C string, SCENE_GLSL. See cells.c.
file(READ "${IN}" frag)
string(FIND "${frag}" "// ---- generated pictures" start)
string(FIND "${frag}" "float luma3(" end)
if(start EQUAL -1 OR end EQUAL -1 OR end LESS start)
	message(FATAL_ERROR "scene-glsl: the generated-pictures section isn't where expected in ${IN}")
endif()
math(EXPR len "${end} - ${start}")
string(SUBSTRING "${frag}" ${start} ${len} glsl)
string(REPLACE "\\" "\\\\" glsl "${glsl}")
string(REPLACE "\"" "\\\"" glsl "${glsl}")
string(REPLACE "\n" "\\n\"\n\"" glsl "${glsl}")
file(WRITE "${OUT}" "// Generated from ${IN}; don't edit.\nstatic const char SCENE_GLSL[] =\n\"${glsl}\";\n")
