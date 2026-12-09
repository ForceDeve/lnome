# The first shell of an FHI window that lnome-files started (see lnome-files/main.c): to the folder it
# was asked for, then on with the user's own startup files. FHI's .zshenv sources this one in place
# of the user's, and reads the others from $FHI_USER_ZDOTDIR.
export FHI_USER_ZDOTDIR="${LNOME_USER_ZDOTDIR:-$HOME}"
ZDOTDIR="$FHI_USER_ZDOTDIR"
if [[ -n "$LNOME_FHI_DIR" && -r "$LNOME_FHI_DIR" ]]; then
  cd -q -- "$(<"$LNOME_FHI_DIR")"
  command rm -f -- "$LNOME_FHI_DIR"
fi
unset LNOME_FHI_DIR LNOME_USER_ZDOTDIR
[[ -r "$ZDOTDIR/.zshenv" ]] && source "$ZDOTDIR/.zshenv"
