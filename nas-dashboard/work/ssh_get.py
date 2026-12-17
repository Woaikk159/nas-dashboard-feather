import os, sys, paramiko

HOST, USER = os.environ["NAS_HOST"], os.environ.get("NAS_USER", "a")
PWD = os.environ["NAS_SSH_PASSWORD"]  # never store the password in the script

def main():
    remote, local = sys.argv[1], sys.argv[2]
    c = paramiko.SSHClient()
    c.set_missing_host_key_policy(paramiko.AutoAddPolicy())
    c.connect(HOST, 22, USER, PWD, timeout=15, look_for_keys=False, allow_agent=False)
    try:
        sftp = c.open_sftp()
        sftp.get(remote, local)
        sftp.close()
        print(f"downloaded {remote} -> {local}")
    finally:
        c.close()

if __name__ == "__main__":
    main()
