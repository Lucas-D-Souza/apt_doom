idf_component_register(
    SRC_DIRS
        "."
    INCLUDE_DIRS
        "."
)

target_compile_options(${COMPONENT_LIB} PRIVATE
    -Wno-error=address
    -Wno-misleading-indentation
    -Wno-format-overflow
    -Wno-format-truncation
    -Wno-stringop-truncation
    -Wno-char-subscripts
    -Wno-missing-field-initializers
    -Wno-unused-function
    -Wno-unused-variable
    -Wno-unused-but-set-variable
    -Wno-sign-compare
    -Wno-maybe-uninitialized
    -Wno-implicit-fallthrough
    -Wno-array-bounds
    -DHAVE_CONFIG_H
    -fjump-tables
    -ftree-switch-conversion
    -O2
)
