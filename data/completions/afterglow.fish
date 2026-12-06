# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Fish completion for afterglow, for Fish 4 or later. Script IDs and their
# commands come from the running Afterglow, through the aglow that afterglow
# runs (aglow run --complete).
#
# One function prints the candidates for the word at the cursor, so that the
# position of a word decides what it is, as it does for afterglow.

# The keybind actions that ctl action runs (afterglow/src/config/Keybinds.cpp).
set -g __afterglow_actions swap_left swap_right swap_up swap_down rotate_panes_clockwise \
    rotate_panes_counterclockwise pane_overview use_package_shaders move_pane_to_tab move_pane_to_window \
    detach_tab save_project switch_project rename_session detach_session switch_session end_script_key_mode cancel_overlay split_right split_down split_left \
    split_up rename_pane close_pane close_other_panes new_window new_tab close_tab close_other_tabs rename_tab choose_tab_color rename_window move_tab_left move_tab_right \
    goto_tab_1 goto_tab_2 goto_tab_3 goto_tab_4 goto_tab_5 goto_tab_6 goto_tab_7 goto_tab_8 goto_tab_9 \
    close_window toggle_fullscreen next_tab previous_tab last_tab show_hints show_last_output show_first_output_on_screen \
    show_last_visited_output copy_mode copy copy_html paste \
    select_all clear_screen clear_scrollback save_scrollback reset notify_on_finish monitor_activity monitor_silence toggle_read_only focus_left focus_right focus_up focus_down equalize_splits \
    toggle_pane_zoom toggle_sync_input resize_left resize_right resize_up resize_down font_bigger font_smaller font_reset font_bigger_all font_smaller_all font_reset_all \
    scroll_page_up scroll_page_down scroll_top scroll_bottom jump_prompt_up jump_prompt_down search \
    command_palette show_menu show_tab_menu reload_config open_config choose_theme manage_packages show_urls_open show_urls_copy unicode_input

# Prints the arguments, one on each line, and nothing when there are none.
function __afterglow_print
    string join \n -- $argv
end

# Prints the aglow that afterglow runs: the one in the directory of its
# executable, with symbolic links resolved. aglow starts faster than
# afterglow, which loads Qt. An afterglow with no path (a function of that
# name) gets the aglow on PATH.
function __afterglow_aglow
    set -l exe (commandline -xpc)[1]
    string match -q -- '*/*' $exe; or set exe (command -s -- $exe)
    if not set -q exe[1]
        echo aglow
        return
    end
    set exe (path resolve -- $exe)
    printf '%s/aglow\n' (path dirname -- $exe)
end

function __afterglow_window
    set -l cur (commandline -ct)
    set -l n (count $argv)
    set -l i 1
    while test $i -le $n
        switch $argv[$i]
            case -e --execute
                # The rest is the program and its arguments. Not
                # __fish_complete_subcommand: it would read the word after an
                # --option=value as that option's value.
                set -l rest (string escape -- $argv[(math $i + 1)..])
                complete -C (string join ' ' -- $rest "$cur")
                return
            case -d --working-directory --title --config -o --override --class
                if test $i -eq $n
                    # The cursor is at the option's value.
                    switch $argv[$i]
                        case -d --working-directory
                            __fish_complete_directories "$cur"
                        case --config
                            __fish_complete_path "$cur"
                    end
                    return
                end
                set i (math $i + 1)
            case --config-reference -h --help --help-all -v --version
                # Each of these is the whole command line.
                return
        end
        set i (math $i + 1)
    end
    if test $n -eq 0; and not string match -q -- '-*' "$cur"
        __afterglow_print ctl\t'Drive a running Afterglow' mux\t'Keep terminal sessions running, and show them in windows' \
            mcp\t'Give an agent a terminal session of its own (MCP server)' \
            pkg\t'List the packages, and turn them on and off' \
            run\t'Run a command of a script' \
            ssh\t'ssh with the remote side prepared' \
            transfer\t'Copy files to and from the computer of the terminal' \
            dnd\t'Drag files and data out of the terminal, and drop them in' \
            icat\t'Show images in the terminal' \
            clipboard\t'Read and write the clipboard, with any MIME type'
        return
    end
    set -l offer
    if test $n -eq 0
        set -a offer --config-reference\t'Print the configuration reference as JSON' \
            -h\t'Show the help' --help\t'Show the help' --help-all\t'Show the help, with the options of Qt' \
            -v\t'Show the version' --version\t'Show the version'
    end
    # The options without their values, for --title=x.
    set -l given (string replace -r -- '=.*' '' $argv)
    # --quick-terminal takes no -e, -d, --title or --hold.
    set -l quick (contains -- --quick-terminal $given; and echo 1)
    set -l window (string match -r -- '^(-d|--working-directory|--title|--hold)$' $given)
    if test -z "$quick"
        contains -- -d $given; or contains -- --working-directory $given
        or set -a offer -d\t'Start in the directory' --working-directory\t'Start in the directory'
        set -a offer -e\t'Run the rest of the command line instead of the shell' \
            --execute\t'Run the rest of the command line instead of the shell'
        contains -- --title $given; or set -a offer --title\t'Give the window a title'
        contains -- --hold $given; or set -a offer --hold\t'Keep the window open after the program exits'
    end
    test -z "$quick" -a -z "$window"; and set -a offer --quick-terminal\t'Show or hide the quick terminal'
    contains -- --config $given; or set -a offer --config\t'Read settings from the file'
    set -a offer -o\t'Override a setting (Group.key=value)' --override\t'Override a setting (Group.key=value)'
    contains -- --class $given; or set -a offer --class\t'Wayland app id for window rules'
    __afterglow_print $offer
end

# The options of a launch that $argv does not give yet; --env and --var can come again.
function __afterglow_launch_offer
    printf '%s\n' --env\t'A variable for the program' --var\t'A user variable of the pane'
    contains -- --hold $argv; or printf '%s\n' --hold\t'Keep the pane after the program exits'
    contains -- --no-focus $argv; or printf '%s\n' --no-focus\t'Keep the focus where it is'
    contains -- --stdin-text $argv; or printf '%s\n' --stdin-text\t'Pane text as standard input'
    contains -- --stdin-ansi $argv; or printf '%s\n' --stdin-ansi\t'With its styles'
end

function __afterglow_ctl
    set -l cur (commandline -ct)
    set -l options -h\t'Show the usage' --help\t'Show the usage' --session\t'Act on a mux session' \
        --socket\t'Talk to the Afterglow at this socket'
    # The generic commands of the suite's clients (PhosphorIpcCli). They take no --session.
    set -l generic call\t'Call a function of a target' list\t'List the targets of the socket' \
        schema\t'Print the JSON Schema of a target' subscribe\t'Print the events of a signal'
    # --session NAME comes before the command. afterglow mux ls lists the
    # names, but a completion runs no program but aglow run --complete. In a
    # pane of a session, the commands act on it as with --session.
    set -l session (set -q AFTERGLOW_SESSION; and test -n "$AFTERGLOW_SESSION"; and echo 1)
    if test "$argv[1]" = --session
        set -q argv[2]; or return
        set -e argv[1..2]
        set session 1
        # The usage only comes first: a command follows.
        set options
        set generic
    else if test "$argv[1]" = --socket
        if not set -q argv[2]
            __fish_complete_path "$cur"
            return
        end
        set -e argv[1..2]
        set options
    end
    if not set -q argv[1]
        if string match -q -- '-*' "$cur"
            __afterglow_print $options
        else
            __afterglow_print ls\t'List panes' run\t'Run a command at the shell prompt of the pane' \
                wait\t'Wait for the command, text, quiet or the end of the pane' send-text\t'Type text into the pane' paste\t'Paste text into the pane' get-text\t'Print pane text' \
                split\t'Split the pane' move-pane\t'Move the pane beside another' \
                detach-tab\t"Move the pane's tab to a new window" move-tab\t"Move the pane's tab to an index" new-tab\t'Open a tab' new-window\t'Open a window' \
                focus\t'Focus the pane' close\t'Close the pane' set-title\t"Set the pane's title" \
                set-tab-title\t"Set the title of the pane's tab" set-window-title\t"Set the title of the pane's window" resize\t'Move an edge of the pane' \
                send-key\t'Type keys by name' scroll\t'Scroll the pane' \
                colors\t"Print the pane's colors" set-colors\t'Set colors of the pane' \
                set-font-size\t'Set the font size' set-opacity\t"Set the window's background opacity" \
                set-user-var\t'Set user variables of the pane' \
                signal-program\t'Send a signal to the program in the foreground' \
                rename-session\t'Give the mux session of the pane a new name' window\t"Change the pane's window" \
                signal\t'Set a shader signal' notify\t'Show a desktop notification' \
                scripts\t'Show script diagnostics' open-directory\t'Open a directory' \
                projects\t'List saved projects' save-project\t'Save the window layout' \
                open-project\t'Open a saved project' action\t'Run a keybind action or start a script command' \
                watch\t'Print events' overlay\t'Run a command over the pane and print its result' \
                screenshot\t'Save the pane, its tab or its window as PNG'
            __afterglow_print $generic
        end
        return
    end
    set -l command $argv[1]
    set -e argv[1]
    set -l n (count $argv)
    set -l positional 0
    set -l i 1
    while test $i -le $n
        switch $argv[$i]
            case --
                # A command to run follows, or text, or nothing that ctl takes.
                if contains -- $command split new-tab new-window overlay
                    set -l rest (string escape -- $argv[(math $i + 1)..])
                    complete -C (string join ' ' -- $rest "$cur")
                end
                return
            case --pane --cwd --layout --direction --cells --pages --prompt --env --var --stdin-text --size --timeout --tail --until --pattern --quiet-ms --wait-text --arg --socket --capture --title -w --width -h --height --position
                # The options after --layout are those of overlay. Elsewhere they are no option of ctl.
                if test $command = overlay; or not contains -- $argv[$i] --capture --title -w --width -h --height --position
                    if test $i -eq $n
                        # The cursor is at the option's value.
                        test $argv[$i] = --cwd; and __fish_complete_directories "$cur"
                        test $argv[$i] = --socket; and __fish_complete_path "$cur"
                        test $argv[$i] = --capture; and __afterglow_print stdout file none
                        test $argv[$i] = --direction; and __afterglow_print left right up down
                        test $argv[$i] = --until; and __afterglow_print finished text quiet closed
                        test $argv[$i] = --stdin-text; and __afterglow_print screen scrollback selection last-output first-output-on-screen last-visited-output
                        test $argv[$i] = --position
                        and __afterglow_print center top bottom left right top-left top-right bottom-left bottom-right
                        return
                    end
                    set i (math $i + 1)
                else if contains -- $argv[$i] -w -h
                    # Words outside overlay, as -x.png is.
                    set positional (math $positional + 1)
                end
            case '-'
                # A lone - is a word for every command: the standard output of
                # screenshot, text for send-text.
                set positional (math $positional + 1)
            case '--*'
            case '-*'
                # -x.png is a word too, except where overlay takes -n, -w and -h.
                test $command != overlay; and set positional (math $positional + 1)
            case '*'
                set positional (math $positional + 1)
        end
        set i (math $i + 1)
    end
    if not string match -q -- '-*' "$cur"
        switch $command:$positional
            case open-directory:0
                __fish_complete_directories "$cur"
                return
            case screenshot:0
                __fish_complete_path "$cur"
                return
            case move-pane:1
                __afterglow_print left right up down new-tab new-window
                return
            case signal:0
                __afterglow_print 0 1 2 3 4 5 6 7
                return
            case signal-program:0
                __afterglow_print INT TERM HUP KILL QUIT USR1 USR2 STOP CONT TSTP WINCH
                return
            case 'send-key:*'
                # Of the many names that send-key takes.
                __afterglow_print enter escape tab backspace space up down left right home end page_up page_down \
                    insert delete f1 f2 f3 f4 f5 f6 f7 f8 f9 f10 f11 f12 ctrl+c ctrl+d ctrl+l ctrl+z
                return
            case action:0
                __afterglow_print $__afterglow_actions
                # The word at the cursor is text, not a pattern: compared, not matched.
                if string match -q -- 'script:*' "$cur"
                    or test "$cur" = "$(string sub -l (string length -- "$cur") -- script:)"
                    # Without that aglow, fish would print "Unknown command" on the line.
                    set -l aglow (__afterglow_aglow)
                    command -q -- $aglow; or return
                    # One connection: ID<TAB>COMMAND<TAB>SUMMARY lines.
                    for entry in ($aglow run --complete --all 2>/dev/null)
                        set -l fields (string split -m 2 \t -- $entry)
                        test -n "$fields[1]" -a -n "$fields[2]"; or continue
                        # printf, not string replace: a '$' in the id would be a group in the replacement.
                        printf 'script:%s.%s\t%s\n' $fields[1] $fields[2] "$fields[3]"
                    end
                end
                return
        end
    end
    set -l offer
    # The options of the generic commands: --arg comes again.
    switch $command
        case call
            set -a offer --arg\t'An argument, NAME=VALUE'
            contains -- --timeout $argv; or set -a offer --timeout\t'Seconds to wait for the answer'
            contains -- --socket $argv; or set -a offer --socket\t'Talk to this socket'
            __afterglow_print $offer
            return
        case list schema subscribe
            contains -- --socket $argv; or set -a offer --socket\t'Talk to this socket'
            __afterglow_print $offer
            return
    end
    # set-colors --all sets every pane: no --pane with it.
    if not contains -- $command ls watch scripts projects open-directory open-project new-window
        contains -- --pane $argv; or begin; test $command = set-colors; and contains -- --all $argv; end
        or set -a offer --pane\t'The pane'
    end
    switch $command
        case ls
            contains -- --json $argv; or set -a offer --json\t'Print JSON'
        case watch
            contains -- --text-changes $argv; or set -a offer --text-changes\t'Print textChanged too'
        case scripts
            contains -- --clear-strikes $argv; or set -a offer --clear-strikes\t'Remove the render graph strikes'
        case run
            for flag in --timeout --tail --json
                contains -- $flag $argv; or set -a offer $flag
            end
        case wait
            for flag in --until --pattern --quiet-ms --timeout --tail --json
                contains -- $flag $argv; or set -a offer $flag
            end
        case send-text paste send-key
            # --stdin takes no text, and the text takes no --stdin.
            if test $command != send-key; and not contains -- --stdin $argv
                contains -- --raw $argv; or set -a offer --raw\t'Send the text as it is'
                test $positional -eq 0; and not contains -- --raw $argv
                and set -a offer --stdin\t'Send standard input'
            end
            # Then a wait for the answer.
            for flag in --wait-text --timeout --tail --json
                contains -- $flag $argv; or set -a offer $flag
            end
        case get-text
            string match -q -r -- '^--(screen|scrollback|selection|last-output|first-output-on-screen|last-visited-output)$' $argv
            or set -a offer --screen\t'The screen' --scrollback\t'The scrollback' --selection\t'The selection' \
                --last-output\t'The output of the last command' \
                --first-output-on-screen\t'The first command output on the screen' \
                --last-visited-output\t'The output that a prompt jump visited last'
            for flag in --ansi --cursor --wrap-markers
                contains -- $flag $argv; or set -a offer $flag
            end
        case screenshot
            string match -q -r -- '^--(tab|window)$' $argv
            or set -a offer --tab\t'The panes of its tab' --window\t'The whole window'
        case split
            string match -q -r -- '^--(left|right|up|down)$' $argv
            or set -a offer --left --right --up --down
            set -a offer (__afterglow_launch_offer $argv)
            # A pane of a mux session takes only --env: its daemon starts the program.
            test -n "$session"; and set offer (string match -v -r -- '^--(var|hold|no-focus|stdin-text|stdin-ansi)' $offer)
        case new-tab new-window
            contains -- --cwd $argv; or set -a offer --cwd\t'Working directory'
            set -a offer (__afterglow_launch_offer $argv)
            # new-window reads no pane, and takes the focus.
            test $command = new-window; and set offer (string match -v -r -- '^--(no-focus|stdin-text|stdin-ansi)' $offer)
            test $command = new-tab; and test -n "$session"
            and set offer (string match -v -r -- '^--(var|hold|no-focus|stdin-text|stdin-ansi)' $offer)
        case focus
            contains -- --direction $argv; or set -a offer --direction\t'Focus the pane on that side'
        case colors
            contains -- --json $argv; or set -a offer --json\t'Print JSON'
        case set-font-size
            contains -- --all $argv; or set -a offer --all\t'Every window'
        case set-colors
            contains -- --all $argv; or contains -- --pane $argv; or set -a offer --all\t'Every pane'
            contains -- --reset $argv; or set -a offer --reset\t'The configured colors first'
        case window
            string match -q -r -- '^--(fullscreen|maximized|normal)$' $argv
            or set -a offer --fullscreen --maximized --normal
            contains -- --size $argv; or set -a offer --size\t'The cells of one pane'
        case resize
            contains -- --direction $argv; or set -a offer --direction\t'The edge that moves'
            contains -- --cells $argv; or set -a offer --cells\t'Cells to move it (2)'
        case scroll
            # LINES or one of the options.
            if test $positional -eq 0; and not string match -q -r -- '^--(pages|prompt|top|bottom)$' $argv
                set -a offer --pages\t'Pages down, up when negative' --prompt\t'Prompts down, up when negative' \
                    --top\t'To the top' --bottom\t'To the bottom'
            end
        case overlay
            contains -- --capture $argv; or set -a offer --capture\t'Where the result comes from'
            contains -- --cwd $argv; or set -a offer --cwd\t'Working directory'
            contains -- --title $argv; or set -a offer --title\t"The pane's title while the command runs"
            contains -- -n $argv; or contains -- --no-stdin $argv
            or set -a offer -n\t'Keep standard input from the command' \
                --no-stdin\t'Keep standard input from the command'
            contains -- -w $argv; or contains -- --width $argv
            or set -a offer -w\t'A popup this wide, in cells or N%' --width\t'A popup this wide, in cells or N%'
            contains -- -h $argv; or contains -- --height $argv
            or set -a offer -h\t'A popup this tall, in cells or N%' --height\t'A popup this tall, in cells or N%'
            contains -- --position $argv; or set -a offer --position\t'Where the popup sits'
            contains -- --border $argv; or contains -- --no-border $argv
            or set -a offer --border\t'Draw a border' --no-border\t'Draw no border'
            contains -- --stdin-text $argv; or set -a offer --stdin-text\t'Pane text as standard input'
            contains -- --stdin-ansi $argv; or set -a offer --stdin-ansi\t'With its styles'
        case open-directory
            contains -- --layout $argv; or set -a offer --layout\t'A saved layout'
        case save-project
            contains -- --overwrite $argv; or set -a offer --overwrite\t'Replace a project with the name'
        case open-project
            contains -- --new $argv; or set -a offer --new\t'Launch the layout again'
            if not contains -- --into-session $argv; and not contains -- --no-session $argv
                set -a offer --into-session\t'Open into a mux session' --no-session\t'Open into a window'
            end
    end
    __afterglow_print $offer
end

function __afterglow_mux
    set -l cur (commandline -ct)
    if not set -q argv[1]
        if string match -q -- '-*' "$cur"
            __afterglow_print -h\t'Show the usage' --help\t'Show the usage'
        else
            __afterglow_print server\t'Run aglow-mux in the foreground' new\t'Create a session' \
                attach\t'Show a session in a window' detach\t'Close the window of a session, and keep the session' \
                rename\t'Give a session a new name' ls\t'List the sessions' \
                kill\t'End a session and its programs'
        end
        return
    end
    set -l command $argv[1]
    set -e argv[1]
    set -l n (count $argv)
    set -l i 1
    while test $i -le $n
        switch $argv[$i]
            case --
                if test $command = new
                    set -l rest (string escape -- $argv[(math $i + 1)..])
                    complete -C (string join ' ' -- $rest "$cur")
                end
                return
            case --name --cwd
                if test $command = new
                    if test $i -eq $n
                        # The cursor is at the option's value. With --ssh,
                        # also after the cursor, it is a directory of that host.
                        test $argv[$i] = --cwd
                        and not contains -- --ssh (commandline -xp)
                        and __fish_complete_directories "$cur"
                        return
                    end
                    set i (math $i + 1)
                end
            case --ssh
                # server takes no option.
                if contains -- $command new attach detach rename ls kill
                    if test $i -eq $n
                        __fish_print_hostnames
                        return
                    end
                    set i (math $i + 1)
                end
        end
        set i (math $i + 1)
    end
    set -l offer
    switch $command
        case new
            contains -- --name $argv; or set -a offer --name\t'The session name'
            contains -- --cwd $argv; or set -a offer --cwd\t'Start in the directory'
            contains -- --detach $argv; or set -a offer --detach\t'Create the session without a window'
            contains -- --agent $argv; or set -a offer --agent\t'Create an agent session'
        case attach
            string match -q -- '-*' "$cur"
            and not contains -- --no-takeover $argv
            and set -a offer --no-takeover\t'Refuse when another window shows the session'
            string match -q -- '-*' "$cur"
            and not contains -- --index $argv
            and set -a offer --index\t'The Nth session of ls, from 0'
            string match -q -- '-*' "$cur"
            and not contains -- --last $argv
            and set -a offer --last\t'The session that a window showed last'
        case kill
            # An empty word is the name of the session.
            string match -q -- '-*' "$cur"
            and not contains -- --force $argv
            and set -a offer --force\t'End it without a question'
            string match -q -- '-*' "$cur"
            and not contains -- --all $argv
            and set -a offer --all\t'End every session'
        case ls
            string match -q -- '-*' "$cur"
            and not contains -- --json $argv
            and set -a offer --json\t'Print a JSON list'
    end
    # A session of another host. An empty word is the name of the session,
    # or nothing for ls.
    if contains -- $command new attach detach rename ls kill; and not contains -- --ssh $argv
        if test $command = new; or string match -q -- '-*' "$cur"
            set -a offer --ssh\t'A session of another host'
        end
    end
    __afterglow_print $offer
end

# afterglow mcp [--session NAME] [--adopt] [--cwd DIR]. No session name is
# offered for --session: a completion runs no program but aglow run --complete.
function __afterglow_mcp
    set -l cur (commandline -ct)
    set -l n (count $argv)
    if test $n -ge 1
        switch $argv[$n]
            case --cwd
                __fish_complete_directories "$cur"
                return
            case --session
                return
        end
    end
    # The usage is the whole command line.
    contains -- -h $argv; or contains -- --help $argv; and return
    set -l offer
    test $n -eq 0; and string match -q -- '-*' "$cur"
    and set -a offer -h\t'Show the usage' --help\t'Show the usage'
    contains -- --session $argv; or set -a offer --session\t'Use or create the session'
    contains -- --adopt $argv; or set -a offer --adopt\t'With --session, make your own session an agent session'
    contains -- --cwd $argv; or set -a offer --cwd\t'Start the first pane in the directory'
    __afterglow_print $offer
end

# afterglow pkg COMMAND [ID] [--yes] [--config FILE]. No package ID is
# offered: a completion runs no program but aglow run --complete.
function __afterglow_pkg
    set -l cur (commandline -ct)
    if not set -q argv[1]
        if string match -q -- '-*' "$cur"
            __afterglow_print -h\t'Show the usage' --help\t'Show the usage'
        else
            __afterglow_print list\t'List the packages' info\t'Show a package' enable\t'Turn a package on' \
                disable\t'Turn a package off' path\t'Print the directory of a package' \
                fork\t'Copy a package into the scripts directory to change it' \
                unfork\t'Remove the copy that fork made' \
                add\t'Install a package by its source or its ID in a package index' \
                update\t'Update the installed packages' remove\t'Remove an installed package' \
                rollback\t'Go back to the packages before the last change' \
                sync\t'Install what packages.lock.json names' \
                verify\t'Check the installed packages against packages.lock.json' \
                search\t'Find packages in the package indexes' \
                index\t'List, add or remove package indexes'
        end
        return
    end
    set -l command $argv[1]
    set -e argv[1]
    if test "$argv[-1]" = --config
        __fish_complete_path "$cur"
        return
    end
    string match -q -- '-*' "$cur"; or return
    set -l offer
    contains -- $command enable unfork add update rollback; and not contains -- --yes $argv
    and set -a offer --yes\t'Do not ask'
    test $command = add; and not contains -- --version $argv
    and set -a offer --version\t'The range of versions'
    test $command = add; and not contains -- --replace $argv
    and set -a offer --replace\t'Replace an installed package of another source'
    test $command = index; and not contains -- --first $argv
    and set -a offer --first\t'Put the new index first'
    contains -- --config $argv; or set -a offer --config\t'The config file to read and write'
    __afterglow_print $offer
end

function __afterglow_complete
    set -l words (commandline -xpc)[2..]
    switch "$words[1]"
        case ssh
            # The rest is ssh's command line.
            __fish_complete_subcommand
        case ctl
            __afterglow_ctl $words[2..]
        case mux
            __afterglow_mux $words[2..]
        case mcp
            __afterglow_mcp $words[2..]
        case pkg
            __afterglow_pkg $words[2..]
        case run transfer dnd icat clipboard
            # These run aglow, which completes the same arguments. Fish loads
            # the completion of aglow only when aglow is on PATH, and afterglow
            # runs the one next to itself: load it here. aglow.fish can load
            # twice, and loads its completions once. The line names that
            # aglow, whose run --complete lists the script commands.
            if not functions -q __aglow_command
                for dir in $fish_complete_path
                    if test -f $dir/aglow.fish
                        source $dir/aglow.fish
                        break
                    end
                end
            end
            if functions -q __aglow_command
                set -l aglow (__afterglow_aglow)
                complete -C "$(string join ' ' -- (string escape -- $aglow $words)) $(commandline -ct)"
            else
                # No completion of aglow: its arguments are files, most likely.
                __fish_complete_path (commandline -ct)
            end
        case '*'
            __afterglow_window $words
    end
end

complete -c afterglow -f -a '(__afterglow_complete)'
