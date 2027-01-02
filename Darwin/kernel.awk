# Reads the symbols and relocations of a kernel layer and the debug information of its objects.

/^(call|cancel)_[A-Za-z0-9_]+$/ {
    name = $0
    sub(/^(call|cancel)_/, "", name)
    entries[name] = 1
    next
}

# The tables of shims are what programs call.
/^Relocation information/ {
    checked = $0 !~ /_shims\)/
    next
}
checked && $NF ~ /^(call|cancel)_/ {
    fail("the kernel layer refers to the entry " $NF)
    next
}

/file format/ {
    checked = 0
    resolve()
    next
}
/^0x[0-9a-f]+:/ {
    die = substr($1, 1, length($1) - 1)
    depth = match(substr($0, length($1) + 1), /[^ ]/)
    tags[die] = $2
    if ($2 == "DW_TAG_subprogram") {
        function_depth = depth
        entry = ""
    } else if (depth <= function_depth) {
        function_depth = 0
        entry = ""
    } else if ($2 == "DW_TAG_formal_parameter" && entry != "" && depth == function_depth + 2) {
        parameters[die] = entry
    }
    next
}
$1 == "DW_AT_name" {
    split($0, quoted, "\"")
    if (tags[die] == "DW_TAG_subprogram") {
        entry = quoted[2] in entries ? quoted[2] : ""
        found[entry] = 1
    }
    next
}
$1 == "DW_AT_APPLE_block" {
    tags[die] = "DW_TAG_subroutine_type"
    next
}
$1 == "DW_AT_type" {
    types[die] = substr($2, 2)
}

END {
    resolve()
    for (name in entries) {
        if (!(name in found)) {
            fail("the parameters of the entry " name " are unknown")
        }
    }
    exit failed
}

function resolve(    parameter, type) {
    for (parameter in parameters) {
        type = types[parameter]
        while (tags[type] ~ /^DW_TAG_(typedef|const_type|volatile_type|restrict_type|atomic_type|pointer_type)$/) {
            type = types[type]
        }
        if (tags[type] == "DW_TAG_subroutine_type") {
            fail("the entry " parameters[parameter] " takes a function")
        }
    }
    split("", parameters)
    split("", tags)
    split("", types)
}

function fail(message) {
    if (!(message in reported)) {
        reported[message] = 1
        print "error: " message
        failed = 1
    }
}
