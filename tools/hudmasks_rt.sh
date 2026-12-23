#!/system/bin/sh
# 把插件的 hud_masks.json（{"regions":[{x1,y1,x2,y2,enabled}]}）转成 cfss_rt --hud-masks 认的格式
# 输出: {"masks":[[x0,y0,x1,y1],...]}  (仅 enabled!=false 的区域)
# 用法: hudmasks_rt.sh <in hud_masks.json> [out.json]   (不带 out 则输出到 stdout)
IN="$1"; OUT="${2:-}"
[ -f "$IN" ] || { echo "usage: hudmasks_rt.sh <hud_masks.json> [out.json]" >&2; exit 2; }
{
  echo '{"masks":['
  awk '
  {
    line=$0
    # 每个 region 通常一行；提取 name/坐标/enabled
    if (line !~ /"x1"/ || line !~ /"y1"/) next
    if (line ~ /"enabled"[ ]*:[ ]*false/) next
    name=""; if (match(line, /"name"[ ]*:[ ]*"[^"]*"/)) { name=substr(line, RSTART, RLENGTH); sub(/.*:[ ]*"/,"",name); sub(/"$/,"",name) }
    x1=""; y1=""; x2=""; y2=""
    if (match(line, /"x1"[ ]*:[ ]*[0-9.]+/)) { x1=substr(line,RSTART,RLENGTH); sub(/.*:[ ]*/,"",x1) }
    if (match(line, /"y1"[ ]*:[ ]*[0-9.]+/)) { y1=substr(line,RSTART,RLENGTH); sub(/.*:[ ]*/,"",y1) }
    if (match(line, /"x2"[ ]*:[ ]*[0-9.]+/)) { x2=substr(line,RSTART,RLENGTH); sub(/.*:[ ]*/,"",x2) }
    if (match(line, /"y2"[ ]*:[ ]*[0-9.]+/)) { y2=substr(line,RSTART,RLENGTH); sub(/.*:[ ]*/,"",y2) }
    if (x1=="" || y1=="" || x2=="" || y2=="") next
    if (n++) printf ",\n"
    printf "  [%s,%s,%s,%s]", x1, y1, x2, y2
  }
  END { print "" }
  ' "$IN"
  echo ']}'
} > "$( [ -n "$OUT" ] && echo "$OUT" || echo /dev/stdout )"
