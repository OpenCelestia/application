#!/bin/sh
# Generate the dynamic-symbol export map for the STATIC-CORE app_main link
# (CONFIG_APP_MAIN_DYNAMIC_CORE_SO=n). Invoked by application/app_main/Makefile.
#
# Why this exists
# ---------------
# With a static core the framework / hardware / SDK archives are folded into
# the executable and their .so are no longer shipped, so dlopen()ed package
# .so (libglass_cam_app.so, ...) cannot resolve the framework symbols they
# reference (AK_BASE_GetOsTimeStamp, camera_manager_init, __cxa_free_exception,
# ...) from those .so any more — the executable has to export them.
#
# A plain -rdynamic would export everything, but the executable ranks FIRST in
# ELF symbol lookup: it would also capture symbols belonging to libraries that
# are still shipped as .so (libcjson.so, libmbedcrypto.so, SDK .so ...), which
# shadows those .so for every dlopen()ed module. So export exactly the set:
#
#   UND(packaged .so)  ∩  (defined(folded .a) ∪ defined(exe's own .o))
#                       −  defined(still-deployed .so)
#
# i.e. "needed by some .so, provided by something we linked into the executable
# (archive OR its own objects — e.g. app_main_get_multimedia), and provided by
# nothing that still ships as .so".
#
# Outputs
# -------
#   $MAP    ld version-script ({ global: <syms>; local: *; };) — keeps .dynsym
#           tiny, unlike --export-dynamic (which cost +1.1MB here).
#   $FORCE  plain symbol list, turned into -Wl,-u,<sym> by the Makefile.
#           Archive semantics: a member is linked only when referenced, so the
#           members holding symbols the executable itself never calls (eh_alloc,
#           plat_common, ...) must be force-loaded before they can be exported.
#
# Env: NM  MAP  FORCE  SOS (all .so to scan for undefined symbols)
#      DEPLOYED (.so that still ship to the target — their symbols stay theirs)
#      SKIP_DEPLOYED (basename prefixes that the packaging step drops in static
#                     mode, e.g. "libstdc++" — create_squashfs.sh removes those
#                     from tmpfs_usr/lib at package time, i.e. AFTER this scan
#                     runs, so they must be excluded here as well)
#      AS  (archives folded into the executable)
#      OBJS (the executable's own object files — only exist after compiling,
#            which is why the Makefile runs this from the link recipe)
# Results are cached: the nm scan is skipped while both outputs are newer than
# every input.
set -e
LC_ALL=C
export LC_ALL
: "${NM:=nm}"
if [ -z "$MAP" ] || [ -z "$FORCE" ]; then
    echo "gen_core_export_map.sh: MAP/FORCE not set" >&2
    exit 1
fi

if [ -f "$MAP" ] && [ -f "$FORCE" ] && [ -s "$FORCE" ] &&
   [ -z "$(find $SOS $DEPLOYED $AS $OBJS -newer "$MAP" 2>/dev/null | head -1)" ]; then
    echo "  export map up to date ($(wc -l < "$FORCE") syms)" >&2
    exit 0
fi

t=$(mktemp -d 2>/dev/null || echo /tmp/gcem.$$)
mkdir -p "$t"
trap 'rm -rf "$t"' EXIT INT TERM

# NOTE: the `|| :` on every nm is required. The loops run in a subshell (they
# feed a pipe), so under `set -e` a single nm returning non-zero (bad archive,
# unsupported format) would silently kill the whole loop — the pipeline still
# exits 0 through awk, so the build would continue with a truncated symbol set
# and the target would fail at dlopen with "symbol not found".
for s in $SOS; do
    [ -f "$s" ] || continue
    $NM -D --undefined-only "$s" 2>/dev/null || :
done | awk '$1 == "U" { sub(/@.*/, "", $2); print $2 }' | sort -u > "$t/need"

for a in $AS; do
    [ -f "$a" ] || continue
    $NM --defined-only "$a" 2>/dev/null || :
done | awk 'NF >= 3 && $2 ~ /^[TDWBRV]$/ { print $3 }' | sort -u > "$t/have_a"

# The executable's own objects: package .so also call back into the app
# (app_main_get_multimedia, app_main_open_framework_handles, ...), and those
# symbols live in no archive at all.
for o in $OBJS; do
    [ -f "$o" ] || continue
    $NM --defined-only "$o" 2>/dev/null || :
done | awk 'NF >= 3 && $2 ~ /^[TDWBRV]$/ { print $3 }' | sort -u > "$t/have_o"

sort -u "$t/have_a" "$t/have_o" > "$t/have"

for s in $DEPLOYED; do
    [ -f "$s" ] || continue
    b=${s##*/}
    drop=0
    for p in $SKIP_DEPLOYED; do
        case $b in $p*) drop=1; break ;; esac
    done
    [ "$drop" -eq 1 ] && continue
    $NM -D --defined-only "$s" 2>/dev/null || :
done | awk 'NF >= 3 && $2 ~ /^[TDWBRV]$/ { print $3 }' | sort -u > "$t/have_so"

if [ -n "$DEBUG" ]; then
    echo "$AS" | tr ' ' '\n' > /tmp/gcem_as.txt
    echo "$NM" > /tmp/gcem_nm.txt
    miss=0
    for a in $AS; do [ -f "$a" ] || miss=$((miss + 1)); done
    echo "  [dbg] as=$(echo $AS | wc -w) missing=$miss objs=$(echo $OBJS | wc -w) sos=$(echo $SOS | wc -w) deployed=$(echo $DEPLOYED | wc -w)" >&2
    echo "  [dbg] need=$(wc -l < "$t/need") have_a=$(wc -l < "$t/have_a") have_o=$(wc -l < "$t/have_o") have=$(wc -l < "$t/have") have_so=$(wc -l < "$t/have_so")" >&2
fi

comm -12 "$t/need" "$t/have" | comm -23 - "$t/have_so" > "$t/exp"
n=$(wc -l < "$t/exp")
{ printf '{ global:\n'; sed 's/^/  /; s/$/;/' "$t/exp"; printf '  local: *;\n};\n'; } > "$MAP"
cp "$t/exp" "$FORCE"
echo "  export map: $n syms -> $MAP" >&2
