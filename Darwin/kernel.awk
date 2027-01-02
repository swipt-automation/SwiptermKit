# Reads the symbols and relocations of a kernel layer and the debug information of its objects.

/^(call|cancel)_[A-Za-z0-9_]+$/ {
    name = $0
    sub(/^(call|cancel)_/, "", name)
    entries[name] = 1
    gates[$0] = name
    next
}

# The tables of shims are what programs call.
/^Relocation information/ {
    table = $0 ~ /_shims\)/
    next
}
$NF ~ /^(call|cancel)_/ {
    if (table) {
        shims[gates[$NF]] = 1
    } else {
        fail("the kernel layer refers to the entry " $NF)
    }
    next
}

/file format/ {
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
        if (entry != "") {
            found[entry] = 1
            functions[die] = entry
        }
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
$1 == "DW_AT_encoding" && $2 == "(DW_ATE_signed)" {
    signed[die] = 1
}
$1 == "DW_AT_byte_size" && $2 == "(0x04)" {
    four_bytes[die] = 1
}

END {
    resolve()
    for (name in entries) {
        if (!(name in found)) {
            fail("the type of the entry " name " is unknown")
        }
    }
    for (gate in gates) {
        name = gates[gate]
        target = gate ~ /^cancel_/ ? "_gate_call_cancelable" : "_gate_call"
        if (name in shims && name in signed32) {
            target = target "_int32"
        }
        print ".private_extern gate_" gate
        print "gate_" gate " = " target
    }
    exit failed
}

function resolve(    fn, parameter, type) {
    for (fn in functions) {
        type = types[fn]
        while (tags[type] ~ /^DW_TAG_(typedef|const_type|volatile_type|atomic_type|enumeration_type)$/) {
            type = types[type]
        }
        if (type in signed && type in four_bytes) {
            signed32[functions[fn]] = 1
        }
    }
    for (parameter in parameters) {
        type = types[parameter]
        while (tags[type] ~ /^DW_TAG_(typedef|const_type|volatile_type|restrict_type|atomic_type|pointer_type)$/) {
            type = types[type]
        }
        if (tags[type] == "DW_TAG_subroutine_type") {
            fail("the entry " parameters[parameter] " takes a function")
        }
    }
    split("", functions)
    split("", signed)
    split("", four_bytes)
    split("", parameters)
    split("", tags)
    split("", types)
}

function fail(message) {
    if (!(message in reported)) {
        reported[message] = 1
        print "error: " message > "/dev/stderr"
        failed = 1
    }
}
