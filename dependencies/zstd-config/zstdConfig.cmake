# Minimal zstd package config: points consumers at the in-tree
# dependencies/zstd targets (no installed zstdConfig.cmake exists).
set(zstd_FOUND 1)
set(zstd_VERSION 1.5.7)

if(NOT TARGET zstd::zstd AND TARGET libzstd_static)
	add_library(zstd::zstd ALIAS libzstd_static)
endif()
