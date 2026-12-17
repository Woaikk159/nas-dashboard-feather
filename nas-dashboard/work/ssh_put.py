import sys, os, paramiko

HOST, USER = os.environ["NAS_HOST"], os.environ.get("NAS_USER", "a")
PWD = os.environ["NAS_SSH_PASSWORD"]  # never store the password in the script

def main():
    local, remote = sys.argv[1], sys.argv[2]
    as_root = "--root" in sys.argv[3:]
    mode = None
    for a in sys.argv[3:]:
        if a.startswith("--mode="):
            mode = a.split("=", 1)[1]
    c = paramiko.SSHClient()
    c.set_missing_host_key_policy(paramiko.AutoAddPolicy())
    c.connect(HOST, 22, USER, PWD, timeout=15, look_for_keys=False, allow_agent=False)
    try:
        sftp = c.open_sftp()
        tmp = "/tmp/up_" + os.path.basename(remote)
        sftp.put(local, tmp)
        sftp.close()
        if as_root:
            cmd = f"sudo -S -p '' install -m {mode or '644'} '{tmp}' '{remote}' && rm -f '{tmp}'"
        else:
            cmd = f"install -m {mode or '644'} '{tmp}' '{remote}' && rm -f '{tmp}'"
        i, o, e = c.exec_command(cmd, timeout=30)
        if as_root:
            i.write(PWD + "\n")
            i.flush()
            i.channel.shutdown_write()
        out = o.read().decode("utf-8", "replace")
        err = e.read().decode("utf-8", "replace")
        rc = o.channel.recv_exit_status()
        if out.strip():
            print(out.strip())
        if err.strip():
            print("[stderr]", err.strip(), file=sys.stderr)
        if rc != 0:
            sys.exit(rc)
        print(f"uploaded {local} -> {remote}")
    finally:
        c.close()

if __name__ == "__main__":
    main()
