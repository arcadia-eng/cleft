function __cleft_subcommand
    set -l words (commandline -opc)
    set -e words[1]
    while test (count $words) -ge 2; and test "$words[1]" = -C
        set -e words[1..2]
    end
    if test (count $words) -eq 0
        test (count $argv) -eq 0
    else
        contains -- "$words[1]" $argv
    end
end

function __cleft_attic_needs_action
    set -l words (commandline -opc)
    set -e words[1]
    while test (count $words) -ge 2; and test "$words[1]" = -C
        set -e words[1..2]
    end
    test (count $words) -eq 1; and test "$words[1]" = attic
end

for name in cleft git-cleft
    complete -c $name -n __cleft_subcommand -f -a 'add list lock unlock move remove repair prune include dedupe gc attic doctor help version'
    complete -c $name -n __cleft_subcommand -s C -x -a '(__fish_complete_directories)'
    complete -c $name -n __cleft_subcommand -s h -l help
    complete -c $name -n __cleft_subcommand -s V -l version
    complete -c $name -n '__cleft_subcommand add' -s b -x
    complete -c $name -n '__cleft_subcommand add' -s B -x
    complete -c $name -n '__cleft_subcommand add' -s f
    complete -c $name -n '__cleft_subcommand add' -o ff
    complete -c $name -n '__cleft_subcommand add' -l force
    complete -c $name -n '__cleft_subcommand add' -s d
    complete -c $name -n '__cleft_subcommand add' -l detach
    complete -c $name -n '__cleft_subcommand add' -s q
    complete -c $name -n '__cleft_subcommand add' -l quiet
    complete -c $name -n '__cleft_subcommand add' -l checkout
    complete -c $name -n '__cleft_subcommand add' -l no-checkout
    complete -c $name -n '__cleft_subcommand add' -l lock
    complete -c $name -n '__cleft_subcommand add' -l reason -x
    complete -c $name -n '__cleft_subcommand add' -l orphan
    complete -c $name -n '__cleft_subcommand add' -l track
    complete -c $name -n '__cleft_subcommand add' -l no-track
    complete -c $name -n '__cleft_subcommand add' -l guess-remote
    complete -c $name -n '__cleft_subcommand add' -l no-guess-remote
    complete -c $name -n '__cleft_subcommand add' -l relative-paths
    complete -c $name -n '__cleft_subcommand add' -l no-relative-paths
    complete -c $name -n '__cleft_subcommand add' -l include
    complete -c $name -n '__cleft_subcommand add' -l no-include
    complete -c $name -n '__cleft_subcommand add' -l json
    complete -c $name -n '__cleft_subcommand add' -l verify -x -a 'stat hash'
    complete -c $name -n '__cleft_subcommand add' -l index-version -x -a '2 3 4'
    complete -c $name -n '__cleft_subcommand add' -l require-cow
    complete -c $name -n '__cleft_subcommand list' -l porcelain
    complete -c $name -n '__cleft_subcommand list' -s z
    complete -c $name -n '__cleft_subcommand list' -s v
    complete -c $name -n '__cleft_subcommand list' -l verbose
    complete -c $name -n '__cleft_subcommand list' -l expire -x
    complete -c $name -n '__cleft_subcommand lock' -l reason -x
    complete -c $name -n '__cleft_subcommand move' -s f
    complete -c $name -n '__cleft_subcommand move' -l force
    complete -c $name -n '__cleft_subcommand remove' -s f
    complete -c $name -n '__cleft_subcommand remove' -l force
    complete -c $name -n '__cleft_subcommand prune' -s n
    complete -c $name -n '__cleft_subcommand prune' -l dry-run
    complete -c $name -n '__cleft_subcommand prune' -s v
    complete -c $name -n '__cleft_subcommand prune' -l verbose
    complete -c $name -n '__cleft_subcommand prune' -l expire -x
    complete -c $name -n '__cleft_subcommand doctor' -l json
    complete -c $name -n '__cleft_subcommand doctor' -s h -l help
    complete -c $name -n '__cleft_subcommand include' -l json
    complete -c $name -n '__cleft_subcommand include' -s h -l help
    complete -c $name -n '__cleft_subcommand dedupe' -l apply
    complete -c $name -n '__cleft_subcommand dedupe' -l json
    complete -c $name -n '__cleft_subcommand dedupe' -s q
    complete -c $name -n '__cleft_subcommand dedupe' -l quiet
    complete -c $name -n '__cleft_subcommand dedupe' -s h -l help
    complete -c $name -n '__cleft_subcommand gc' -s n -l dry-run
    complete -c $name -n '__cleft_subcommand gc' -l older-than -x -a '0 1h 6h 12h 24h 7d'
    complete -c $name -n '__cleft_subcommand gc' -l attic
    complete -c $name -n '__cleft_subcommand gc' -l json
    complete -c $name -n '__cleft_subcommand gc' -s h -l help
    complete -c $name -n __cleft_attic_needs_action -f -a 'list restore drop'
    complete -c $name -n '__cleft_subcommand attic' -l json
    complete -c $name -n '__cleft_subcommand attic' -s h -l help
    complete -c $name -n '__cleft_subcommand repair' -l relative-paths
    complete -c $name -n '__cleft_subcommand repair' -l no-relative-paths
end
