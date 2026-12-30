"""GDB pretty-printers for Native Quds types (QudsString, Optional, Result, List)."""
import gdb


class QudsStringPrinter:
    def __init__(self, val):
        self.val = val

    def to_string(self):
        tag = int(self.val["tag"])
        if tag == 1:
            length = int(self.val["inline_len"])
            data = self.val["u"]["sso"].string("utf-8", length=length)
            return f'"{data}" (sso, {length}B)'
        elif tag == 2:
            heap = self.val["u"]["heap"]
            length = int(heap["byte_len"])
            rc = int(heap["rc"])
            data = heap["data"].string("utf-8", length=length)
            return f'"{data}" (heap rc={rc}, {length}B)'
        else:
            length = int(self.val["u"]["lit"]["byte_len"])
            data = self.val["u"]["lit"]["data"].string("utf-8", length=length)
            return f'"{data}" (lit, {length}B)'


class QudsOptionalPrinter:
    def __init__(self, val):
        self.val = val

    def to_string(self):
        if bool(self.val["has_value"]):
            return f'Present({self.val["value"]})'
        return "missing"


class QudsResultPrinter:
    def __init__(self, val):
        self.val = val

    def to_string(self):
        if bool(self.val["is_ok"]):
            return f'Ok({self.val["u"]["ok"]})'
        return f'Error({self.val["u"]["err"]})'


class QudsListPrinter:
    def __init__(self, val):
        self.val = val

    def to_string(self):
        ptr = self.val["ptr"]
        if int(ptr) == 0:
            return "List(null)"
        length = int(ptr["len"])
        rc = int(ptr["rc"])
        items = [str(ptr["data"][i]) for i in range(min(length, 16))]
        suffix = ", ..." if length > 16 else ""
        return f'List(len={length}, rc={rc})[{", ".join(items)}{suffix}]'


def quds_lookup(val):
    tname = str(val.type.strip_typedefs().tag or val.type.name or "")
    if tname == "QudsString":
        return QudsStringPrinter(val)
    if tname.startswith("quds_opt_"):
        return QudsOptionalPrinter(val)
    if tname.startswith("quds_res_"):
        return QudsResultPrinter(val)
    if tname.startswith("quds_list_"):
        return QudsListPrinter(val)
    return None


gdb.pretty_printers.append(quds_lookup)
