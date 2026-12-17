# work/ 运维脚本

这些是部署到 NAS 的辅助脚本。**脚本不再保存地址和密码**；运行前先在当前 PowerShell 会话设置环境变量
`NAS_HOST`、`NAS_SSH_PASSWORD`（只存在进程环境里，不要写进任何文件），`NAS_USER` 可选，默认 `a`。

```powershell
$env:NAS_SSH_PASSWORD = '<在会话里临时输入>'
$env:NAS_HOST = '<NAS 的局域网 IP>'

# 远程执行普通命令（命令从标准输入读入）
"hostname" | python work\ssh_run.py

# 远程以 root 执行（脚本会通过 stdin 把密码交给 sudo -S，不出现在命令行里）
"systemctl restart nas-dashboard" | python work\ssh_run.py --sudo

# 上传 / 下载
python work\ssh_put.py dashboard.py /opt/nas-dashboard/dashboard.py --root --mode=755
python work\ssh_get.py /tmp/x.png .\x.png
```

注意：脚本使用 Paramiko 的 `AutoAddPolicy()`，不会校验证书/主机指纹；只应在可信局域网使用。
