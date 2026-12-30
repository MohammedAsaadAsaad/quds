"""LLDB type summary providers for Native Quds types."""


def quds_string_summary(valobj, _internal_dict):
    tag = valobj.GetChildMemberWithName("tag").GetValueAsUnsigned()
    if tag == 1:
        length = valobj.GetChildMemberWithName("inline_len").GetValueAsUnsigned()
        sso = valobj.GetChildMemberWithName("u").GetChildMemberWithName("sso")
        data = sso.GetPointeeData(0, length) if sso.TypeIsPointerType() else sso.GetData()
        raw = bytes(data.uint8[:length]).decode("utf-8", errors="replace")
        return f'"{raw}" (sso, {length}B)'
    if tag == 2:
        heap = valobj.GetChildMemberWithName("u").GetChildMemberWithName("heap")
        length = heap.GetChildMemberWithName("byte_len").GetValueAsUnsigned()
        rc = heap.GetChildMemberWithName("rc").GetValueAsUnsigned()
        text = heap.GetChildMemberWithName("data").GetSummary() or ""
        return f'{text} (heap rc={rc}, {length}B)'
    lit = valobj.GetChildMemberWithName("u").GetChildMemberWithName("lit")
    text = lit.GetChildMemberWithName("data").GetSummary() or '""'
    return f'{text} (lit)'


def __lldb_init_module(debugger, _internal_dict):
    debugger.HandleCommand(
        'type summary add -F quds_lldb.quds_string_summary QudsString'
    )
