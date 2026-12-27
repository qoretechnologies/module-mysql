#!/bin/bash

set -e
set -x

ENV_FILE=/tmp/env.sh

. ${ENV_FILE}

# setup MODULE_SRC_DIR env var
cwd=`pwd`
if [ -z "${MODULE_SRC_DIR}" ]; then
    if [ -e "$cwd/src/qore-mysql-module.h" ] || [ -e "$cwd/src/mysql.cpp" ]; then
        MODULE_SRC_DIR=$cwd
    else
        MODULE_SRC_DIR=$WORKDIR/module-mysql
    fi
fi
echo "export MODULE_SRC_DIR=${MODULE_SRC_DIR}" >> ${ENV_FILE}

echo "export QORE_UID=1000" >> ${ENV_FILE}
echo "export QORE_GID=1000" >> ${ENV_FILE}

. ${ENV_FILE}

export MAKE_JOBS=4

# The native fix also covers ARM64 when this job is scheduled on that runner.
if [ "$(uname -m)" = aarch64 ]; then
    connector_root=$(mktemp -d /tmp/qore-mariadb.XXXXXX)
    "${MODULE_SRC_DIR}/patches/build-mariadb.sh" "$connector_root"
    export LD_LIBRARY_PATH="$connector_root/install/lib/mariadb:${LD_LIBRARY_PATH:-}"
fi
python3 "${MODULE_SRC_DIR}/test/mariadb-async-context.py"

# build module and install
echo && echo "-- building module --"
mkdir -p ${MODULE_SRC_DIR}/build
cd ${MODULE_SRC_DIR}/build
cmake .. -DCMAKE_BUILD_TYPE=debug -DCMAKE_INSTALL_PREFIX=${INSTALL_PREFIX}
make -j${MAKE_JOBS}
"${CXX:-c++}" -std=c++17 "../test/mysql-diagnostic.cpp" -o mysql-diagnostic-test
./mysql-diagnostic-test
"${CXX:-c++}" -std=c++17 "../test/mysql-host.cpp" -o mysql-host-test
./mysql-host-test
make install

# add Qore user and group
if ! grep -q "^qore:x:${QORE_GID}" /etc/group; then
    addgroup -g ${QORE_GID} qore
fi
if ! grep -q "^qore:x:${QORE_UID}" /etc/passwd; then
    adduser -u ${QORE_UID} -D -G qore -h /home/qore -s /bin/bash qore
fi

# own everything by the qore user
chown -R qore:qore ${MODULE_SRC_DIR}
if [ -n "${connector_root:-}" ]; then
    chown -R qore:qore "$connector_root"
fi

# run the tests
export QORE_MODULE_DIR=${MODULE_SRC_DIR}/qlib:${MODULE_SRC_DIR}/build:${QORE_MODULE_DIR}
cd ${MODULE_SRC_DIR}
# the tests must load the modules that this job built, not the copies that the image already has
${MODULE_SRC_DIR}/test/docker_test/check-loaded-modules.sh ${MODULE_SRC_DIR}/build gosu qore:qore

# wait for the database server to accept connections; the GitLab "services" keyword starts the
# container but does not wait for the server inside it to finish initializing, and without this
# the tests race the server and skip themselves for lack of a connection
echo && echo "-- waiting for the database server --"
db_ready=0
for i in $(seq 1 60); do
    if gosu qore:qore qore -e '%new-style
Datasource ds(ENV.QORE_DB_CONNSTR_MYSQL); ds.open(); ds.close();' >/dev/null 2>&1; then
        db_ready=1
        break
    fi
    sleep 1
done
if [ ${db_ready} -eq 0 ]; then
    echo "database server at ${QORE_DB_CONNSTR_MYSQL} did not accept connections" >&2
    exit 1
fi

gosu qore:qore python3 test/test_commit_outcome.py -v
gosu qore:qore python3 test/test_loaded_plugin.py -v
for test in test/*.qtest; do
    gosu qore:qore qore -b --enable-debug "$test" -vv
done

# ... and they still do once the tests have run
${MODULE_SRC_DIR}/test/docker_test/check-loaded-modules.sh ${MODULE_SRC_DIR}/build gosu qore:qore
