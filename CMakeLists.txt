cmake_minimum_required(VERSION 3.5...3.29)

project(qore-mysql-module VERSION 2.6)

set(CMAKE_MODULE_PATH ${CMAKE_SOURCE_DIR}/cmake)

include(CheckCXXCompilerFlag)
include(CheckCXXSourceCompiles)
include(CheckCXXSymbolExists)

find_package(Qore 0.9 REQUIRED)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(CMAKE_THREAD_PREFER_PTHREAD ON)
set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)
if(CMAKE_USE_PTHREADS_INIT)
message(STATUS "Found POSIX Threads: TRUE")
else(CMAKE_USE_PTHREADS_INIT)
message(STATUS "Found POSIX Threads: FALSE")
message(FATAL_ERROR "POSIX threads does not seem to be supported on this platform, aborting")
endif()

if (DEFINED ENV{MySQL_INCLUDE_DIR})
    set(MySQL_INCLUDE_DIR $ENV{MySQL_INCLUDE_DIR})
endif()
if (DEFINED ENV{MySQL_LIBS})
    set(MySQL_LIBS $ENV{MySQL_LIBS})
endif()
if (DEFINED ENV{MySQL_LIBS_R})
    set(MySQL_LIBS_R $ENV{MySQL_LIBS_R})
endif()

find_package(MySQL REQUIRED)

set(CMAKE_REQUIRED_INCLUDES ${MySQL_INCLUDE_DIR})
set(CMAKE_REQUIRED_LIBRARIES ${MySQL_LIBS_R})
check_cxx_symbol_exists(mysql_stmt_prepare mysql.h HAVE_MYSQL_STMT)
check_cxx_symbol_exists(mysql_commit mysql.h HAVE_MYSQL_COMMIT)
check_cxx_symbol_exists(mysql_set_character_set mysql.h HAVE_MYSQL_SET_CHARACTER_SET)
check_cxx_symbol_exists(mysql_library_init mysql.h HAVE_MYSQL_LIBRARY_INIT)
check_cxx_symbol_exists(mysql_real_connect_start mysql.h HAVE_MYSQL_REAL_CONNECT_START)
check_cxx_symbol_exists(mysql_get_socket mysql.h HAVE_MYSQL_GET_SOCKET)
check_cxx_source_compiles("
#include <mysql.h>
int main(void) {
    MYSQL* db = nullptr;
    return db && db->net.vio ? static_cast<int>(db->net.fd) : 0;
}" HAVE_MYSQL_NET_FD)
check_cxx_symbol_exists(mysql_set_local_infile_handler mysql.h HAVE_MYSQL_SET_LOCAL_INFILE_HANDLER)
check_cxx_source_compiles("
#include <mysql.h>
int main(void) {
    enum mysql_option option = MYSQL_OPT_LOCAL_INFILE;
    return static_cast<int>(option);
}" HAVE_MYSQL_OPT_LOCAL_INFILE)
check_cxx_source_compiles("
#include <mysql.h>
int main(void) {
    enum mysql_option option = MARIADB_OPT_RESTRICTED_AUTH;
    return static_cast<int>(option);
}" HAVE_MARIADB_OPT_RESTRICTED_AUTH)
unset(CMAKE_REQUIRED_INCLUDES)
unset(CMAKE_REQUIRED_LIBRARIES)

set(CMAKE_REQUIRED_INCLUDES ${QORE_INCLUDE_DIR})
set(CMAKE_REQUIRED_LIBRARIES ${QORE_LIBRARY})
check_cxx_source_compiles("
#include <qore/Qore.h>
int main(void){
#if (QORE_MODULE_API_MAJOR == 0 && QORE_MODULE_API_MINOR < 7)
#error
#endif
return 0;
}" QORE_HAS_DATASOURCE_PORT)
unset(CMAKE_REQUIRED_INCLUDES)
unset(CMAKE_REQUIRED_LIBRARIES)

check_cxx_compiler_flag(-fvisibility=hidden HAVE_GCC_VISIBILITY)

configure_file(${CMAKE_SOURCE_DIR}/cmake/config.h.cmake config.h)

include_directories(${MySQL_INCLUDE_DIR})

set(CPP_SRC
  src/mysql.cpp
  src/QoreMysqlBulkLoad.cpp
)

set(module_name "mysql")

set(QORE_DOX_TMPL_SRC
    docs/guide-mysqlcapabilities.dox.tmpl
  docs/mainpage.dox.tmpl
    docs/guide-mysqlbind.dox.tmpl
    docs/guide-mysqlerrorinfo.dox.tmpl
    docs/guide-mysqlnativebulkload.dox.tmpl
    docs/guide-mysqloptions.dox.tmpl
    docs/guide-mysqlreleasenotes.dox.tmpl
    docs/guide-mysqlstoredprocs.dox.tmpl
    docs/guide-mysqltrans.dox.tmpl
)

add_library(${module_name} MODULE ${CPP_SRC})

if (DEFINED ENV{DOXYGEN_EXECUTABLE})
    set(DOXYGEN_EXECUTABLE $ENV{DOXYGEN_EXECUTABLE})
endif()

qore_external_binary_module(${module_name} ${PROJECT_VERSION} ${MySQL_LIBS_R} Threads::Threads)

qore_dist(${PROJECT_VERSION})

qore_config_info()

# NOTE: find_package(Doxygen) called in qore_external_binary_module()
if (DOXYGEN_FOUND)
    qore_wrap_dox(QORE_DOX_SRC ${QORE_DOX_TMPL_SRC})
    add_custom_target(QORE_MOD_DOX_FILES DEPENDS ${QORE_DOX_SRC})
    add_dependencies(docs-module QORE_MOD_DOX_FILES)
endif()
