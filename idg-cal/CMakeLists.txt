# Copyright (C) 2020 ASTRON (Netherlands Institute for Radio Astronomy)
# SPDX-License-Identifier: GPL-3.0-or-later

find_package(
  Python
  COMPONENTS Interpreter Development.Module NumPy
  REQUIRED)

# Load pybind11 *after* finding Python, otherwise pybind11 may use a different
# Python version.
add_subdirectory(${CMAKE_SOURCE_DIR}/external/pybind11
                 ${CMAKE_BINARY_DIR}/external/pybind11)

if(LIBDIRAC_FOUND)
  pybind11_add_module(calibration calibration.cpp)
  target_include_directories(calibration SYSTEM
                             PRIVATE ${pybind11_INCLUDE_DIRS})
  target_include_directories(calibration PRIVATE ${IDG_INCLUDE_DIR})
  target_link_libraries(
    calibration PRIVATE ${IDG_LIBRARY} xtensor xtensor-python xtensor-blas
                        Python::NumPy)
  install(
    TARGETS calibration
    COMPONENT libraries
    LIBRARY DESTINATION ${PYTHON_INSTALL_DIR})
endif()

# Install Python modules.
install(
  FILES #        __init__.py
        h5parmwriter.py
        idgcaldpstepbase.py
        idgcaldpstep_scalar.py
        idgcaldpstep_phase_only.py
        idgcaldpstep_phase_only_bfgs.py
        idgcaldpstep_rapthor.py
        idgcaldpstep_rapthor_dirac.py
        basisfunctions.py
        idgcalutils.py
  DESTINATION ${PYTHON_INSTALL_DIR})

add_test(
  NAME idgcal
  COMMAND python3 -m pytest -v
          --junitxml=${CMAKE_CURRENT_BINARY_DIR}/unittest_idgcal.xml .
  WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/unit_tests)
set_tests_properties(idgcal PROPERTIES LABELS "unit")
