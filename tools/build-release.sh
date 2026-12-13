#!/bin/sh
# 把 plugin.program.sipclient 打成可分发的 addon zip（放进 GitHub Release 用）
set -e
cd "$(dirname "$0")/.."

BIN="plugin.program.sipclient/bin/sipclientd"
if [ ! -f "$BIN" ]; then
  echo "缺少 $BIN"
  echo "先在交叉编译环境里编出 sipclientd，拷到该路径再打包。"
  exit 1
fi

mkdir -p dist
rm -f dist/sipclient-addon.zip
zip -r -q dist/sipclient-addon.zip plugin.program.sipclient \
  -x '*__pycache__*' -x '*.pyc' -x '*.DS_Store'

echo "已生成 dist/sipclient-addon.zip"
wc -c < dist/sipclient-addon.zip
md5sum dist/sipclient-addon.zip