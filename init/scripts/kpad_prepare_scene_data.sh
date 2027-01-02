#!/system/bin/sh
# Prepare SceneBoard's per-user data roots before AppSpawn mounts its sandbox.
# The donor AppSpawn bind-mounts /data/app/el{1..5}/100/<category>/com.ohos.sceneboard
# (and the el1 skills/aot/system_optimize directories) with check-action-status;
# bm install only creates the bundle database entries, not these app sandbox
# roots.  Same layout as the OnePlus 13 prepare-scene-data.sh.
set -e
[ $# = 1 ] || exit 2
SCENE_UID=$1
case "$SCENE_UID" in ''|*[!0-9]*) exit 2;; esac
[ "$SCENE_UID" -ge 20000000 ] && [ "$SCENE_UID" -lt 20200000 ] || exit 2
for level in 1 2 3 4 5; do
    for category in base database log; do
        path=/data/app/el$level/100/$category/com.ohos.sceneboard
        mkdir -p "$path"
        chown "$SCENE_UID:$SCENE_UID" "$path"
        chmod 0700 "$path"
    done
done
for path in /data/app/el1/skills/public/com.ohos.sceneboard \
    /data/app/el1/100/aot_compiler/ark_profile/com.ohos.sceneboard \
    /data/app/el1/100/system_optimize/com.ohos.sceneboard; do
    mkdir -p "$path"
    chown "$SCENE_UID:$SCENE_UID" "$path"
    chmod 0700 "$path"
done

# b367: the reference package also runs prepare-desktop-resources.sh before
# SceneBoard starts.  Its per-user theme/wallpaper roots were missing from
# kpad-dirs.tsv, so ThemeServiceAbility had no /themes/100/{a,b}/system to load.
for path in \
    /data/service/el1/public/wallpaper/100 \
    /data/service/el1/public/themes/100 \
    /data/service/el1/public/themes/100/a \
    /data/service/el1/public/themes/100/a/app \
    /data/service/el1/public/themes/100/a/skin \
    /data/service/el1/public/themes/100/a/system \
    /data/service/el1/public/themes/100/b \
    /data/service/el1/public/themes/100/b/app \
    /data/service/el1/public/themes/100/b/skin \
    /data/service/el1/public/themes/100/b/system \
    /data/service/el1/public/themes/100/fa \
    /data/service/el1/public/themes/100/share \
    /data/log/libinput; do
    mkdir -p "$path"
    if [ "$path" = /data/log/libinput ]; then
        chown 6696:6696 "$path"
        chmod 0755 "$path"
    else
        chown 3817:3817 "$path"
        case "$path" in
            */wallpaper/100) chmod 0770 "$path" ;;
            *) chmod 0775 "$path" ;;
        esac
    fi
done
# Seed the donor default theme into both A/B slots when this image has it and
# the slot is absent/empty (same rule as the reference prepare script).
DEFAULT_THEME=/sys_prod/variant/region_comm/china/resource/themes/theme/default
if [ -f "$DEFAULT_THEME/description.json" ] && [ -f "$DEFAULT_THEME/lock/manifest.json" ]; then
    for side in a b; do
        dest=/data/service/el1/public/themes/100/$side/system
        if [ ! -e "$dest" ] || { [ -d "$dest" ] && [ -z "$(ls -A "$dest" 2>/dev/null)" ]; }; then
            tmp=/data/service/el1/public/themes/100/$side/.dsu-system-seed-$$
            rm -rf "$tmp"
            mkdir -p "$tmp"
            if cp -R "$DEFAULT_THEME/." "$tmp/" 2>/dev/null; then
                chown -R 3817:3817 "$tmp"
                chmod 0775 "$tmp"
                if [ -d "$dest" ]; then rmdir "$dest" 2>/dev/null || true; fi
                if mv "$tmp" "$dest" 2>/dev/null; then
                    echo "Seeded default theme $DEFAULT_THEME -> $dest"
                else
                    echo "Seeded temp $tmp but could not move to $dest"
                fi
            else
                echo "Failed to copy default theme $DEFAULT_THEME -> $tmp"
                rm -rf "$tmp"
            fi
        else
            echo "Theme slot already populated: $dest"
        fi
    done
else
    echo "Default theme resource unavailable: $DEFAULT_THEME (description.json/lock/manifest.json missing)"
fi
