# note

## reproc 在 window 下

`reproc` 使用了 `winsock2` , 如果被其他 lsp 劫持，就会报错。

```pwsh
# 查看
netsh winsock show catalog | Select-Object -First 40

# 重置
netsh winsock reset
```

## reproc 的 线程

`stop` 调用了 `wait`，所以要注意不要有冲突
