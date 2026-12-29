"""Insert TSC markers only in a private copy. Fail if a site becomes ambiguous."""
from pathlib import Path
import sys

root = Path(sys.argv[1])
detail = sys.argv[2] == "detail"
sites = []

def instrument(path, edits, extra=""):
    p = root / path
    text = p.read_text()
    for anchor, before, after, deep in edits:
        if deep and not detail:
            continue
        assert text.count(anchor) == 1, (path, anchor)
        line = text.index(anchor)
        pad = text[text.rfind("\n",0,line)+1:line]
        assert not pad.strip(), pad
        def insert(mark):
            if len(mark)!=1:
                return mark
            if sys.argv[2] == "minimal" and mark not in "AyK":
                return ""
            sites.append(f"{path}\t{mark}\t{anchor.splitlines()[0]}")
            return f"Probe::mark('{mark}');"
        text = text.replace(anchor, (insert(before)+"\n"+pad if before else "") + anchor
                            + ("\n"+pad+insert(after) if after else ""))
    p.write_text('#include "probe.h"\n' + extra + text)

def dump(role):
    extra = f" Capcomp::runtime_probe_dump('{role}');" if detail else ""
    return f"if (transaction.data_size == 17) {{ Probe::dump('{role}');{extra} }}"

instrument("binder/binder.cc", [
    ("auto &call = state.calls.back();","y","",False),
    ("state.calls.pop_back();","p","q",True),
    ("append(out, found->secctx ? Br_transaction_secctx : Br_transaction);","y","",False),
    ("case Bc_free: {","","f",True),
    ("device.slots.erase(slot);","","F",True),
    ("state.waiting = !state.awaiting() && state.stack.empty();","","h",True),
    ("state.waiting = false;","H","",True),
    ("return write_guest(space, address, request) ? result : -EFAULT;","x","",True),
    ("auto fd = uint32_t(r.rdi);","u","",True),
])
instrument("binder/binder_ipc.cc", [
    ("auto target = context_client(device.hardware);",dump("C"),"",False),
    ("long result = make_gate(device, call.reply, call.label, true);","g","G",False),
    ("long result = encode(thread, device, transaction, caps, outgoing, extra, owner);","e","E",True),
    ("auto reply = l4_ipc_call(target.cap(), l4_utcb(), tag,","s","",False),
    ("return l4_msgtag_has_error(reply) ? -EPIPE : l4_msgtag_label(reply) ? -EINVAL : 0;","t","",True),
    ("auto &pending = state.calls.back();","P","",True),
    ("message.tag = l4_ipc_wait(l4_utcb(), &message.label, timeout);","","r",False),
    ("message.capture();\n        runtime_lock();","m","L",True),
    ("check_deletions(*device);","D","",True),
    ("device->objects.deletion_irq->unmask();","","J",True),
    ("ok = receive_frame(*process, *files, *device, message);","d","b",True),
    ("l4_ipc_reply(L4_INVALID_CAP, l4_utcb(), l4_msgtag(ok ? 0 : -L4_EACCESS, 0, 0, 0),","A","",False),
    ("if (device)\n                device->wake();","w","W",True),
    ("if (state.stack.empty() || state.awaiting() || (transaction.flags & One_way))",dump("S"),"",False),
    ("long result = encode(thread, device, transaction, {}, outgoing, extra);","T","E",False),
    ("auto tag = l4_ipc_call(request.route.front().get().cap(), l4_utcb(),","S","",False),
    ("auto error = l4_ipc_error(tag, l4_utcb());","","a",True),
    ("if (error == L4_IPC_SETIMEOUT || (!error && l4_msgtag_label(tag) == -L4_EAGAIN))","l","",True),
    ("release_reply_gates(retired);","U","V",False),
    ("r.message.tag = r.state.interrupt->wait(&r.message.label);","i","R",False),
    ("auto &message = r.message;","j","",True),
    ("call.response.flags = message.words[1];","B","",False),
    ("l4_ipc_reply(L4_INVALID_CAP, l4_utcb(), l4_msgtag(status, 0, 0, 0),\n                 l4_timeout(L4_IPC_TIMEOUT_0, L4_IPC_TIMEOUT_NEVER));","K","k",False),
], "namespace Capcomp { void runtime_probe_dump(char); }\n" if detail else "")
if detail:
    instrument("linux/syscalls/dispatch.cc", [
        ("runtime_lock();\n    auto &thread = *current;","1","2",True),
        ("r->rax = dispatch_locked(*r, thread);","3","4",True),
        ("runtime_unlock();\n    if (thread.next_image)", "5","",True),
        ("if (thread.next_image)", "6","",True),
    ])
    instrument("linux/syscalls/lifecycle.cc", [
        ("pthread_cond_wait(&runtime_changed, &runtime_mutex);","7","8",True),
        ("receive(arg);\n    runtime_lock();","","9",True),
        ("pthread_cond_broadcast(&runtime_changed);","N","n",True),
    ])
    with (root/"linux/syscalls/lifecycle.cc").open("a") as f:
        f.write("\nnamespace Capcomp { void runtime_probe_dump(char); void runtime_probe_dump(char role) { Probe::dump(role=='C'?'L':'M'); } }\n")
(root/"sites.tsv").write_text("\n".join(sites)+"\n")
