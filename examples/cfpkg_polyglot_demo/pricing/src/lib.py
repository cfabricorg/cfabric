@cfabric_extern
def c_adjust(units: i32) -> i32:
    pass

@cfabric_export
def py_quote(units: i32) -> i32:
    return c_adjust(units) + 2
