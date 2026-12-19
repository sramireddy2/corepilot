# Eight independent build steps of one second each. Stands in for a project whose build
# is one job of a sweep: `cmake --build` runs as many steps at once as
# CMAKE_BUILD_PARALLEL_LEVEL says, which CorePilot sets.
cmake_minimum_required(VERSION 3.16)
project(corepilot_example NONE)

foreach(step RANGE 1 8)
  add_custom_target(step${step} ALL COMMAND sleep 1 COMMENT "step ${step}")
endforeach()
