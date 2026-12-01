# Percona Server with component_mle on Ubuntu 26.04: the JVM worker
# (JavaScript, Java, Python + numpy) and, when the build has them, the CPython
# worker (Python + numpy) and the V8 worker (JavaScript). Built by
# build-image.sh from a release build installed into stage/ (cmake --install),
# with the GraalVM runtime in lib/plugin/mle/jdk
# (the image is made from a local build; a reproducible multi-stage build
# comes later).
FROM ubuntu:26.04

# The libraries mysqld, its plugins and the MLE binaries need (from ldd of the
# installed tree on Ubuntu 26.04); libpython for the CPython worker
# (LANGUAGE CPYTHON), python3.14-venv for mle_package install cpython; libnode
# for the V8 worker (LANGUAGE JS).
RUN apt-get update \
 && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
      libaio1t64 libatomic1 libcurl4t64 libfido2-1 libgssapi-krb5-2 libkrb5-3 \
      libldap2 libnuma1 libsasl2-2 libssl3t64 libtinfo6 libtirpc3t64 libzstd1 \
      zlib1g tini ca-certificates \
      libpython3.14 python3.14-venv libnode127 \
 && apt-get clean && rm -rf /var/lib/apt/lists/*

# mysqld runs as mysql; MLE workers run as mysqld's user (19 §2).
RUN groupadd --system mysql && useradd --system --gid mysql --home /var/lib/mysql \
      --shell /usr/sbin/nologin mysql

COPY stage/ /usr/local/mysql/
COPY my.cnf /etc/mysql/my.cnf
COPY mle-entrypoint.sh /usr/local/bin/mle-entrypoint.sh

ENV PATH=/usr/local/mysql/bin:$PATH
# UTF-8 for the clients in the container (no locale: they fall back to latin1).
ENV LANG=C.UTF-8
RUN mkdir -p /var/lib/mysql /var/run/mysqld /var/lib/mysql-mle-packages \
 && chown mysql:mysql /var/lib/mysql /var/run/mysqld \
 && chmod 0755 /var/lib/mysql-mle-packages \
 && mysqld --version \
 && /usr/local/mysql/lib/plugin/mle/mle_aot_cache

VOLUME ["/var/lib/mysql", "/var/lib/mysql-mle-packages"]
EXPOSE 3306

# OCI labels (Docker Hub shows them); without them the image inherits ubuntu's.
# build-image.sh passes the version (cmake/packaging.cmake), the MLE commit, the
# server commit and, if MLE_SOURCE_URL is set, the source repository.
ARG MLE_VERSION=unknown MLE_REVISION=unknown SERVER_REVISION=unknown MLE_CREATED= MLE_SOURCE_URL=
LABEL org.opencontainers.image.title="Percona Server for MySQL with MLE" \
      org.opencontainers.image.description="Percona Server for MySQL with the Multi-Language Engine (component_mle): stored functions and procedures in JavaScript, Python and Java" \
      org.opencontainers.image.vendor="Percona" \
      org.opencontainers.image.licenses="GPL-2.0-only" \
      org.opencontainers.image.version="$MLE_VERSION" \
      org.opencontainers.image.revision="$MLE_REVISION" \
      org.opencontainers.image.created="$MLE_CREATED" \
      org.opencontainers.image.source="$MLE_SOURCE_URL" \
      org.opencontainers.image.base.name="ubuntu:26.04" \
      com.percona.server.revision="$SERVER_REVISION"
ENTRYPOINT ["/usr/bin/tini", "--", "/usr/local/bin/mle-entrypoint.sh"]
CMD ["mysqld"]
