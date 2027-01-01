#!/bin/sh
# 把文本资源嵌入为 C 字符串头文件。
# 用法：tools/embed.sh INPUT OUTPUT SYMBOL
# 只使用 POSIX sh/awk，不依赖 Python/Node，供构建期生成 build/generated/web_assets.h。
set -eu
if [ "$#" -ne 3 ]; then
    echo "usage: $0 INPUT OUTPUT SYMBOL" >&2
    exit 2
fi
input=$1
output=$2
symbol=$3
guard="SHELLLOOM_GENERATED_$(printf '%s' "$symbol" | tr '[:lower:]' '[:upper:]')_H"
mkdir -p "$(dirname "$output")"
{
    echo "/* 自动生成：来自 ${input}；请编辑源文件后重新构建，勿直接修改。 */"
    echo "#ifndef $guard"
    echo "#define $guard"
    echo "static const char $symbol[] ="
    awk '
        {
            gsub(/\\/, "\\\\");
            gsub(/"/, "\\\"");
            printf "\"%s\\n\"\n", $0
        }
    ' "$input"
    echo ";"
    echo "#endif"
} > "$output.tmp"
mv "$output.tmp" "$output"
