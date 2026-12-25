#!/system/bin/sh
# 把插件的 hud_masks.json（{"regions":[{x1,y1,x2,y2,enabled},...]}，单行或多行对象均可）
# 转成 cfss_rt --hud-masks 认的格式
# 输出: {"masks":[[x0,y0,x1,y1],...]}  (仅 enabled!=false 的区域)
# 用法: hudmasks_rt.sh <in hud_masks.json> [out.json]   (不带 out 则输出到 stdout)
IN="$1"; OUT="${2:-}"
[ -f "$IN" ] || { echo "usage: hudmasks_rt.sh <hud_masks.json> [out.json]" >&2; exit 2; }
{
  echo '{"masks":['
  awk '
    BEGIN { depth=0; acc=""; inreg=0; n=0 }
    function val(acc, key,   v) {
      v = ""
      if (match(acc, "\"" key "\"[ ]*:[ ]*\"[^\"]*\"")) { v = substr(acc, RSTART, RLENGTH); sub(/.*"[ ]*:[ ]*"/, "", v); sub(/"$/, "", v) }
      else if (match(acc, "\"" key "\"[ ]*:[ ]*-?[0-9.]+")) { v = substr(acc, RSTART, RLENGTH); sub(/.*:[ ]*/, "", v) }
      else if (match(acc, "\"" key "\"[ ]*:[ ]*(true|false)")) { v = substr(acc, RSTART, RLENGTH); sub(/.*:[ ]*/, "", v) }
      return v
    }
    function flush(   x1,y1,x2,y2,en) {
      x1=val(acc,"x1"); y1=val(acc,"y1"); x2=val(acc,"x2"); y2=val(acc,"y2"); en=val(acc,"enabled")
      acc=""; depth=0
      if (x1=="" || y1=="" || x2=="" || y2=="") return
      if (en=="false") return
      if (n++) printf ",\n"
      printf "  [%s,%s,%s,%s]", x1, y1, x2, y2
    }
    /"regions"[ ]*:/ { inreg=1; acc=""; depth=0; next }
    inreg && depth==0 {
      if (/\{/) {
        line=$0
        depth += gsub(/\{/, "{", line); depth -= gsub(/\}/, "}", line)
        acc=$0
        if (depth<=0) flush()
      }
      next
    }
    inreg && depth>0 {
      line=$0
      depth += gsub(/\{/, "{", line); depth -= gsub(/\}/, "}", line)
      acc = acc " " $0
      if (depth<=0) flush()
      next
    }
    END { print "" }
  ' "$IN"
  echo ']}'
} > "$( [ -n "$OUT" ] && echo "$OUT" || echo /dev/stdout )"
