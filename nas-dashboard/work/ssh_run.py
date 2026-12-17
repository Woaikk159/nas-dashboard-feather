import os, shlex, sys, paramiko

HOST, USER = os.environ["NAS_HOST"], os.environ.get("NAS_USER", "a")
PWD = os.environ["NAS_SSH_PASSWORD"]  # never store the password in the script
use_sudo = "--sudo" in sys.argv[1:]
c = paramiko.SSHClient()
c.set_missing_host_key_policy(paramiko.AutoAddPolicy())
c.connect(HOST, 22, USER, PWD, timeout=10, look_for_keys=False, allow_agent=False)
try:
    cmd = sys.stdin.read()
    remote = ("sudo -S -p '' sh -c " + shlex.quote(cmd)) if use_sudo else cmd
    i, o, e = c.exec_command(remote, timeout=60)
    if use_sudo:
        i.write(PWD + "\n")
        i.flush()
        i.channel.shutdown_write()
    out = o.read().decode("utf-8", "replace")
    err = e.read().decode("utf-8", "replace")
    rc = o.channel.recv_exit_status()
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    print(out)
    if err.strip():
        print("[stderr]", err, file=sys.stderr)
    print("[exit]", rc)
finally:
    c.close()
