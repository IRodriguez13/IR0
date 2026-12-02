# SPDX-License-Identifier: GPL-3.0-only
# Bash completion for the IR0 manual namespace.
# Source this file after bash-completion is loaded:
#   source scripts/completions/ir0-man.bash
# Then use: man ir0 <TAB>

_ir0_man_topics() {
    local cur="${COMP_WORDS[COMP_CWORD]-}"
    local prev="${COMP_WORDS[COMP_CWORD-1]-}"

    # The namespace form is intentionally limited to the second word so the
    # system's normal man completion remains available for all other calls.
    if [[ ${COMP_CWORD:-0} -eq 2 && ${COMP_WORDS[1]-} == ir0 ]]; then
        local paths=${IR0_MAN_PATHS:-}
        if [[ -z $paths ]]; then
            paths="$(manpath 2>/dev/null || true)"
        fi
        local topics=() directory page basename
        local old_ifs=$IFS
        IFS=:
        for directory in $paths; do
            [[ -d $directory/man7 ]] || continue
            for page in "$directory"/man7/IR0-*.7 "$directory"/man7/ir0-*.7; do
                [[ -f $page ]] || continue
                basename=${page##*/}
                basename=${basename%.7}
                basename=${basename#IR0-}
                basename=${basename#ir0-}
                topics+=("$basename")
            done
        done
        IFS=$old_ifs
        # Keep output stable and avoid duplicate topics from multiple prefixes.
        if ((${#topics[@]})); then
            local unique
            unique=$(printf '%s\n' "${topics[@]}" | LC_ALL=C sort -u)
            COMPREPLY=( $(compgen -W "$unique" -- "$cur") )
        else
            COMPREPLY=()
        fi
        return 0
    fi

    # Delegate to the distribution completion for ordinary `man` usage.
    if declare -F _man >/dev/null 2>&1; then
        _man "$@"
    else
        COMPREPLY=()
    fi
}

complete -F _ir0_man_topics man
