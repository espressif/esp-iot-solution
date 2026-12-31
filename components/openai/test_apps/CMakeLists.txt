# The following lines of boilerplate have to be in your project's CMakeLists
# in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.5)

include($ENV{IDF_PATH}/tools/cmake/version.cmake)
if(IDF_VERSION_MAJOR LESS 6)
    set(idf_test_components "$ENV{IDF_PATH}/tools/unit-test-app/components")
else()
    set(idf_test_components "$ENV{IDF_PATH}/tools/test_apps/components")
endif()

set(EXTRA_COMPONENT_DIRS "${idf_test_components}"
                         "$ENV{IDF_PATH}/examples/common_components/protocol_examples_common"
                         "../../openai/")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(openai_test)
