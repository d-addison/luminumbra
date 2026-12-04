#!/usr/bin/env python3
"""Require --hidden-window on every documented graphical-client launch command.

The owner uses the host while captures run, so every recipe, README and script
usage text that launches the graphical client or its QA scenario build must keep its window hidden. This
is a cheap text scan (no build): it joins continuation lines, finds command
lines that launch the client, and requires the flag per launch command.

Model. One lexer per shell (posix, powershell, cmd) turns a logical line into
commands, each a list of complete arguments. It applies that shell's quote and
escape rules, drops comments and redirections, and splits commands at the
unquoted boundary operators: ; && || | |& a single & (background in posix and
cmd), a newline, a subshell parenthesis in posix and a script-block brace in
PowerShell. One recognizer then reads each command's arguments:

* the client binary at command position (alone, or after a wrapper such as
  sudo, env or ssh), or followed by an option flag, is a launch; the binary as
  the value of another option (a runner's client path option), in a URL, as a
  build target or in prose is not;
* PowerShell Start-Process is rewritten to the child's command line (the
  -ArgumentList value or array is joined and split like a Windows command line);
* a shell wrapper (sh/bash/zsh -c, ssh host, eval, powershell -Command, cmd /c,
  Invoke-Expression, su -c) carries a command string. That string is segmented
  with the payload's own shell and each command in it is validated on its own.
  ssh, eval and powershell -Command run their arguments joined with spaces, so
  a later argument of the wrapper is part of that command; bash -c and cmd /c
  do not append theirs, so a later argument never supplies the flag there. A
  payload is validated when it names the client binary or a tracked client
  variable;
* wrapper options are parsed (sudo -E and env -i are switches, sudo -u user
  takes a value), so the client after a wrapper's switches is a launch; echo,
  printf and the like print their arguments and never launch;
* a POSIX command substitution stays part of its command (an assignment or a
  launch around it is one command) and its body is validated as nested commands.
  The body runs in a subshell, so its assignments end with it. The closing
  parenthesis search skips quotes, nested substitutions and comments, and text
  nested deeper than MAX_SUBSTITUTION_DEPTH is rejected when it names the client;
* env -S / --split-string is a command string and is validated like a payload;
  ssh and eval leave the launch decision to their payload, and lookup-only
  modes (command -v, sudo -l) never launch. A tracked client variable is a
  launch wherever a wrapper runs it (xvfb-run -a "$client").

The flag must be a whole argument of the launching command, after the binary.
Text inside a quoted argument (for example 'out --hidden-window capture.json')
is never a flag. A command whose quotes do not balance cannot be parsed, so any
launch in it counts as lacking the flag.

Append the marker named by EXEMPT to a line (or the line above it) for a
deliberate visible-window recipe. Variable assignments and invocations are
applied in command order. Python files are scanned inside their string literals
(and in docstring text outside them).

PowerShell versus POSIX syntax decides how arguments are formed. A .ps1 file,
or a markdown fence tagged powershell/pwsh/ps1, is PowerShell; a .sh file or a
fence tagged sh/bash/shell/zsh is POSIX; anything else is PowerShell only when
the command itself starts in PowerShell syntax (the & call operator or a PS
prompt at its start, or Start-Process at command position). In PowerShell a
native command receives an unquoted comma as literal text, so out.json,--hidden-window
is ONE argument; commas separate elements only inside @( ) and ( ) groups and
in the argument list of a cmdlet such as Start-Process. In POSIX an unquoted
comma is always part of one argument.
"""

from __future__ import annotations

import argparse
import ast
import os
import re
import sys
from pathlib import Path
from typing import NamedTuple

FLAG = "--hidden-window"
EXEMPT = "hidden-window-lint: exempt"
SCAN_DIRECTORIES = ("docs", "tools")
SCAN_SUFFIXES = {".md", ".txt", ".py", ".ps1", ".sh"}
SKIP_DIRECTORIES = {".git", "__pycache__", "node_modules", "build"}
# These carry command-line fixtures for the scan itself.
SKIP_FILES = {"tools/ci/check_client_hidden_window.py", "tools/ci/test_check_client_hidden_window.py"}
MAX_FILE_BYTES = 4 * 1024 * 1024

BINARY = "luminumbra_client"  # Cheap substring prefilter for the patterns below.
BINARY_PATTERN = re.compile(r"luminumbra_client(?:_qa)?_app(?:\.exe)?(?![\w/\\])")
# An argument that is the client binary itself, with an optional path (no option=value, no URL).
BINARY_WORD = re.compile(r"(?:[A-Za-z]:[\\/])?(?:[^=:]*[\\/])?luminumbra_client(?:_qa)?_app(?:\.exe)?")
OPTION_NEXT = re.compile(r"--[A-Za-z]")
CONTINUATION = re.compile(r"(?:\\|`|\^)\s*$")
FENCE = re.compile(r"^\s*(```|~~~)\s*([\w+-]*)")
FENCE_LINE = re.compile(r"^\s*(?:```|~~~)[\w+-]*\s*$")
INLINE_CODE = re.compile(r"`([^`\n]+)`")
# Recognised prompt forms only: `$ ` and a PowerShell `PS C:\\work> `. A leading `>` is a redirection.
PROMPT = re.compile(r"^\s*(?:PS(?:\s[^>\n]*)?>(?:\s+|$))?(?:\$\s+)*")
VARIABLE_ASSIGNMENT = re.compile(r"\$\{?(\w+)\}?\s*=(?!=)|(?:^|[\s;])(?:export\s+)?(\w+)=")
PY_STRING = re.compile(r"""(?P<quote>['"])(?P<body>(?:\\.|(?!(?P=quote)).)*)(?P=quote)""")
# PowerShell is recognised from command-position syntax only, never from text inside an argument.
POWERSHELL_PROMPT = re.compile(r"\s*(?:PS[^>\n]*>|&(?=[\s'\"$.(]))", re.IGNORECASE)
POWERSHELL_COMMAND = re.compile(r"\s*(?:Start-Process|saps)(?=\s)", re.IGNORECASE)
POWERSHELL_FENCES = {"powershell", "pwsh", "ps1", "ps", "psh"}
POSIX_FENCES = {"sh", "bash", "shell", "zsh"}
REDIRECTION = re.compile(r">>|>\||>&|>|<<<|<<|<&|<>|<")
PLACEHOLDER = re.compile(r"<[A-Za-z][\w.|-]*>")  # Usage text such as <Seconds>, not a redirection.
CMDLET = re.compile(r"[A-Za-z]+-[A-Za-z][A-Za-z0-9]*")
CMDLET_ALIASES = {"start", "saps", "iex", "icm"}
START_PROCESS = {"start-process", "start", "saps"}
START_PROCESS_VALUES = ("filepath", "argumentlist", "workingdirectory", "windowstyle", "verb", "credential",
                        "environment", "redirectstandarderror", "redirectstandardinput", "redirectstandardoutput")
START_PROCESS_SWITCHES = ("wait", "passthru", "nonewwindow", "loaduserprofile", "usenewenvironment")
POSIX_SHELLS = {"sh", "bash", "zsh", "dash", "ksh", "ash", "mksh", "fish"}
COMMAND_STRING_FLAG_PROGRAMS = {"su", "runuser", "script", "flock"}
POWERSHELL_SHELLS = {"powershell", "pwsh"}
POWERSHELL_COMMAND_FLAG = re.compile(r"-c(?:o(?:m(?:m(?:a(?:nd?)?)?)?)?)?", re.IGNORECASE)
POSIX_COMMAND_FLAG = re.compile(r"-[A-Za-z]*c[A-Za-z]*")
CMD_COMMAND_FLAGS = {"/c", "/k", "/r"}
SSH_VALUE_OPTIONS = set("bcDEeFIiJLlmOopQRSWw")
# Programs that run the command that follows them, so the client after one is at command position.
PREFIX_WRAPPERS = {"sudo", "doas", "env", "nohup", "time", "timeout", "exec", "command", "nice", "setsid",
                   "stdbuf", "xvfb-run", "wsl", "ssh", "eval", "taskset", "ionice", "unbuffer", "arch", "su",
                   "runuser", "script", "flock", "watch"}
# Options that take a value, per wrapper. Any other option of a wrapper is a switch (sudo -E, env -i).
WRAPPER_VALUE_OPTIONS = {
    "sudo": {"-u", "-g", "-h", "-p", "-C", "-D", "-R", "-T", "-U", "-r", "-t", "--user", "--group", "--host",
             "--prompt", "--close-from", "--chdir", "--chroot", "--command-timeout", "--other-user", "--role",
             "--type"},
    "doas": {"-u", "-C"},
    "env": {"-u", "-C", "-S", "--unset", "--chdir", "--split-string"},
    "timeout": {"-s", "-k", "--signal", "--kill-after"},
    "nice": {"-n", "--adjustment"},
    "ionice": {"-c", "-n", "-p", "-P", "-u", "--class", "--classdata", "--pid", "--pgid", "--uid"},
    "stdbuf": {"-i", "-o", "-e", "--input", "--output", "--error"},
    "xvfb-run": {"-s", "-n", "-e", "-f", "-w", "-p"},
    "wsl": {"-d", "-u", "--distribution", "--user", "--cd"},
    "taskset": {"-c"},
    "time": {"-f", "-o", "--format", "--output"},
    "exec": {"-a"},
    "flock": {"-w", "-E", "--timeout", "--conflict-exit-code"},
    "watch": {"-n", "--interval"},
}
# Positional arguments a wrapper takes before the command it runs (timeout 5 cmd, taskset 0x3 cmd, flock file cmd).
WRAPPER_POSITIONALS = {"timeout": 1, "taskset": 1, "flock": 1}
# Wrappers whose options are parsed here; ssh, su and the like carry a command string that _payloads reads.
OPTION_PARSED_WRAPPERS = set(WRAPPER_VALUE_OPTIONS) | {"nohup", "command", "setsid", "unbuffer", "arch"}
LEADING_KEYWORDS = {"!", "{", "then", "do", "else"}
# Programs whose arguments are text, never a command line to run.
TEXT_PROGRAMS = {"echo", "printf", "print", "write-host", "write-output", "cat", "type"}
ASSIGNMENT_WORD = re.compile(r"[A-Za-z_]\w*=")
COMPLEX_ARGUMENT = re.compile(r"[\s;&|<>()]")
MAX_DEPTH = 6
MAX_SUBSTITUTION_DEPTH = 32  # Nested $( ) levels the lexer follows before it gives up on the text.
# Programs whose arguments are a command string that _payloads validates, so the words after them are not a command line.
COMMAND_STRING_WRAPPERS = {"ssh", "eval"}
# Option letters that make a wrapper only look a name up or validate credentials, so it never runs the command.
LOOKUP_LETTERS = {"command": "vV", "sudo": "lvV"}
LOOKUP_OPTIONS = {"--help", "--version"}
WRAPPER_LOOKUP_OPTIONS = {"sudo": {"--list", "--validate"}}
COMMENT_CONTEXT = " \t\r\n;&|()<>"  # A # after one of these starts a shell comment.


class Finding(NamedTuple):
    path: str
    line: int
    text: str


class Word(NamedTuple):
    """One complete argument: its value after quote removal and the source text it came from."""

    text: str
    raw: str
    joined: bool = False  # PowerShell array element joined to the previous word by a comma
    grouped: bool = False  # First word of a PowerShell ( ) or @( ) group


class Command(NamedTuple):
    words: tuple[Word, ...]
    raw: str
    shell: str
    depth: int = 0  # Substitution nesting: a command in a $( ) body runs in a subshell of its parent
    masked: str = ""  # raw with the = of nested substitution bodies hidden, so only the command's own assignments show


class _NestingLimit(Exception):
    """Raised when $( ) substitutions nest deeper than MAX_SUBSTITUTION_DEPTH."""


def _joined_lines(lines: list[str]) -> list[tuple[int, str]]:
    """Return (first line number, text) for each logical line."""
    logical: list[tuple[int, str]] = []
    start = 0
    pending: list[str] = []
    for index, line in enumerate(lines):
        if not pending:
            start = index
        if CONTINUATION.search(line) and not FENCE_LINE.match(line):  # A bare ``` fence is not a backtick continuation.
            pending.append(CONTINUATION.sub("", line).rstrip() + " ")
            continue
        pending.append(line)
        logical.append((start + 1, "".join(pending)))
        pending = []
    if pending:
        logical.append((start + 1, "".join(pending)))
    return logical


def _client_variables(text: str) -> set[str]:
    """Names assigned a graphical client path anywhere in the file."""
    names: set[str] = set()
    for line in text.splitlines():
        if BINARY_PATTERN.search(line) is None:
            continue
        for match in VARIABLE_ASSIGNMENT.finditer(line):
            if BINARY_PATTERN.search(line, match.end()) is not None:
                names.add(match.group(1) or match.group(2))
    return names


def _is_cmdlet(name: str) -> bool:
    """Whether a PowerShell command word names a cmdlet, whose arguments are parsed in expression mode."""
    return CMDLET.fullmatch(name) is not None or name.lower() in CMDLET_ALIASES


class _Lexer:
    """Split text into commands and complete arguments with one shell's quoting rules.

    POSIX: single quotes are literal, double quotes honour a backslash before a
    quote, backslash, $, backtick or newline, and a backslash outside quotes
    escapes the next character. PowerShell: a doubled single quote inside single
    quotes is one quote, a doubled double quote or a backtick escapes inside
    double quotes, and a backtick escapes outside quotes. cmd: double quotes and
    a caret escape. Quotes that do not close make the result unbalanced; the
    rest of the text is then kept as one argument.

    Commands end at an unquoted ;, &&, ||, |, |&, newline or single & (the
    background operator; the PowerShell call operator & at the start of a command
    is not a boundary). Redirections (> >> 2>&1 >&2 &> <) and their targets are
    dropped, and an unquoted # at the start of a word begins a comment. A
    PowerShell comma is literal text inside a native command's argument, and an
    element separator inside a ( ) group or in a cmdlet's arguments.
    """

    def __init__(self, text: str, shell: str, nesting: int = 0) -> None:
        self.text = text
        self.shell = shell
        self.nesting = nesting
        self.spans: list[tuple[int, int]] = []
        self.powershell = shell == "powershell"
        self.commands: list[Command] = []
        self.balanced = True
        self.words: list[Word] = []
        self.chars: list[str] = []
        self.started = False
        self.word_start = 0
        self.segment_start = 0
        self.depth = 0
        self.native = True
        self.drop_next = False
        self.joined_next = False
        self.grouped_next = False
        self.glue = False

    def begin_word(self, index: int) -> None:
        if not self.started:
            self.started = True
            self.word_start = index

    def end_word(self, index: int) -> None:
        if not self.started:
            return
        raw = self.text[self.word_start:index]
        value = "".join(self.chars)
        self.chars = []
        self.started = False
        if self.drop_next:
            self.drop_next = False
            return
        if self.powershell and not self.words and value == "." and raw == ".":
            return  # Dot-source operator.
        if self.powershell and not self.words:
            self.native = not _is_cmdlet(value)
        self.words.append(Word(value, raw, self.joined_next, self.grouped_next))
        self.joined_next = False
        self.grouped_next = False

    def boundary(self, index: int, resume: int) -> int:
        self.end_word(index)
        if self.words:
            self.commands.append(Command(tuple(self.words), self.text[self.segment_start:index].strip(), self.shell,
                                         0, self.masked(self.segment_start, index)))
        self.spans = [span for span in self.spans if span[0] >= index]
        self.words = []
        self.native = True
        self.drop_next = False
        self.joined_next = False
        self.grouped_next = False
        self.glue = False
        self.segment_start = resume
        return resume

    def masked(self, start: int, stop: int) -> str:
        """Text[start:stop] with the = of each nested substitution hidden: those assignments are not this command's."""
        pieces: list[str] = []
        position = start
        for first, last in self.spans:
            if first < start or last > stop:
                continue
            pieces.append(self.text[position:first])
            pieces.append(self.text[first:last].replace("=", "\0"))
            position = last
        pieces.append(self.text[position:stop])
        return "".join(pieces).strip()

    def single_quote(self, index: int) -> int:
        text = self.text
        while True:
            if index >= len(text):
                self.balanced = False
                return len(text)
            if text[index] == "'":
                if self.powershell and text.startswith("'", index + 1):
                    self.chars.append("'")
                    index += 2
                    continue
                return index + 1
            self.chars.append(text[index])
            index += 1

    def double_quote(self, index: int) -> int:
        text = self.text
        while True:
            if index >= len(text):
                self.balanced = False
                return len(text)
            char = text[index]
            if char == '"':
                if self.shell != "posix" and text.startswith('"', index + 1):
                    self.chars.append('"')
                    index += 2
                    continue
                return index + 1
            if self.powershell and char == "`" and index + 1 < len(text):
                self.chars.append(text[index + 1])
                index += 2
                continue
            if self.shell == "posix" and char == "\\" and index + 1 < len(text) and text[index + 1] in '"\\$`\n':
                self.chars.append(text[index + 1])
                index += 2
                continue
            if self.shell == "posix" and char == "$" and text.startswith("(", index + 1):
                index = self.substitution(index)
                continue
            if self.shell == "cmd" and char == "^" and index + 1 < len(text) and text[index + 1] == '"':
                self.chars.append('"')
                index += 2
                continue
            self.chars.append(char)
            index += 1

    def substitution(self, index: int) -> int:
        """Consume a POSIX $( ) at index as part of the current word and validate its body as nested commands.

        The enclosing command keeps the whole substitution as one argument, so an
        assignment or a launch around it stays one command. The body is segmented
        on its own and its commands follow the enclosing command's own order.
        """
        text = self.text
        if self.nesting >= MAX_SUBSTITUTION_DEPTH:
            raise _NestingLimit
        end = _substitution_end(text, index + 2, self.nesting + 1)
        body = text[index + 2:end - 1] if end is not None else text[index + 2:]
        nested, balanced = _Lexer(body, self.shell, self.nesting + 1).run()
        self.commands.extend(command._replace(depth=command.depth + 1) for command in nested)
        if end is None or not balanced:
            self.balanced = False
        stop = end if end is not None else len(text)
        self.spans.append((index, stop))
        self.chars.append(text[index:stop])
        return stop

    def run(self) -> tuple[list[Command], bool]:
        text = self.text
        length = len(text)
        escape = {"powershell": "`", "cmd": "^"}.get(self.shell, "\\")
        index = 0
        while index < length:
            char = text[index]
            if char in "\r\n":
                index = self.boundary(index, index + 1)
                continue
            if char.isspace():
                if not self.glue:
                    self.end_word(index)
                index += 1
                continue
            self.glue = False
            following = text[index + 1:index + 2]
            if char == "#" and not self.started and self.shell != "cmd":
                while index < length and text[index] not in "\r\n":
                    index += 1  # A comment runs to the end of its line; the next line is a command again.
                continue
            if char == "'" and self.shell != "cmd":
                self.begin_word(index)
                index = self.single_quote(index + 1)
            elif char == '"':
                self.begin_word(index)
                index = self.double_quote(index + 1)
            elif char == escape:
                if following in ("\r", "\n"):
                    index += 2  # Line continuation.
                    continue
                self.begin_word(index)
                self.chars.append(following if following else char)
                index += 2
            elif char == "$" and following == "{" and text.find("}", index) != -1:
                end = text.find("}", index)
                self.begin_word(index)
                self.chars.append(text[index:end + 1])
                index = end + 1
            elif char == "$" and following == "(":
                if self.powershell:
                    self.end_word(index)
                    index += 1
                else:
                    self.begin_word(index)
                    index = self.substitution(index)
            elif char == "@" and self.powershell and following in ("(", "{") and not self.started:
                index += 1
            elif char in "()" and self.powershell:
                self.end_word(index)
                self.depth = self.depth + 1 if char == "(" else max(0, self.depth - 1)
                self.joined_next = False
                self.grouped_next = char == "("
                index += 1
            elif char in "(){}" and (self.powershell or char in "()"):
                index = self.boundary(index, index + 1)
            elif char == ";":
                index = self.boundary(index, index + 1)
            elif char == "|":
                index = self.boundary(index, index + (2 if following in ("|", "&") else 1))
            elif char == "&":
                if following == "&":
                    index = self.boundary(index, index + 2)
                elif following == ">" and not self.powershell:
                    self.end_word(index)
                    index += 3 if text.startswith(">>", index + 1) else 2
                    self.drop_next = True
                elif self.powershell and not self.words and not self.started:
                    index += 1  # Call operator.
                else:
                    index = self.boundary(index, index + 1)
            elif char in "<>":
                index = self.redirection(index)
            elif char == "," and self.powershell:
                if self.depth > 0 or not self.native:
                    self.end_word(index)
                    self.joined_next = True
                else:
                    self.begin_word(index)
                    self.chars.append(",")
                    self.glue = True
                index += 1
            else:
                self.begin_word(index)
                self.chars.append(char)
                index += 1
        self.boundary(length, length)
        return self.commands, self.balanced

    def redirection(self, index: int) -> int:
        text = self.text
        placeholder = PLACEHOLDER.match(text, index) if text[index] == "<" else None
        if placeholder:
            self.begin_word(index)
            self.chars.append(placeholder.group())
            return placeholder.end()
        if text[index] == "<" and self.powershell:
            self.begin_word(index)  # PowerShell has no input redirection.
            self.chars.append("<")
            return index + 1
        if text.startswith("(", index + 1) and not self.powershell:
            return self.boundary(index, index + 1)  # Process substitution.
        value = "".join(self.chars)
        if self.started and (value.isdigit() or value == "*") and text[self.word_start:index] == value:
            self.chars = []
            self.started = False  # A file descriptor prefix such as the 2 of 2>&1.
        else:
            self.end_word(index)
        match = REDIRECTION.match(text, index)
        self.drop_next = True
        return match.end() if match else index + 1


def _substitution_end(text: str, index: int, depth: int = 1) -> int | None:
    """The index after the ) that closes a POSIX $( whose body starts at index, or None if it never closes.

    Single and double quotes, nested substitutions (also inside double quotes)
    and comments are skipped, so a ) in any of them does not close the body.
    """
    if depth > MAX_SUBSTITUTION_DEPTH:
        raise _NestingLimit
    start = index
    parentheses = 1
    length = len(text)
    while index < length:
        char = text[index]
        if char == "\\":
            index += 2
            continue
        if char == "'":
            closing = text.find("'", index + 1)
            if closing == -1:
                return None
            index = closing + 1
            continue
        if char == '"':
            closing_quote = _double_quote_end(text, index + 1, depth)
            if closing_quote is None:
                return None
            index = closing_quote
            continue
        if char == "$" and text.startswith("(", index + 1):
            inner = _substitution_end(text, index + 2, depth + 1)
            if inner is None:
                return None
            index = inner
            continue
        if char == "#" and (index == start or text[index - 1] in COMMENT_CONTEXT):
            while index < length and text[index] not in "\r\n":
                index += 1
            continue
        if char == "(":
            parentheses += 1
        elif char == ")":
            parentheses -= 1
            if parentheses == 0:
                return index + 1
        index += 1
    return None


def _double_quote_end(text: str, index: int, depth: int) -> int | None:
    """The index after the " that closes a double-quoted string whose text starts at index, or None."""
    length = len(text)
    while index < length:
        char = text[index]
        if char == "\\":
            index += 2
        elif char == '"':
            return index + 1
        elif char == "$" and text.startswith("(", index + 1):
            inner = _substitution_end(text, index + 2, depth + 1)
            if inner is None:
                return None
            index = inner
        else:
            index += 1
    return None


def _segment(text: str, shell: str) -> tuple[list[Command], bool]:
    """The commands of text under shell's rules, and whether every quote balanced."""
    return _Lexer(text, shell).run()


def _command_texts(scope: str, syntax: str | None = None) -> list[str]:
    """Source text of each command in a scope (used to track variable assignments)."""
    try:
        commands, _ = _segment(_strip_prompt(scope), _shell_for(scope, syntax))
    except _NestingLimit:
        return []
    return [command.masked for command in commands if command.depth == 0]


def _strip_prompt(scope: str) -> str:
    """Drop a leading shell prompt such as `$ ` or `PS C:\\work> `; a leading `>` is a redirection, not a prompt."""
    return scope[PROMPT.match(scope).end():]


def _unquoted_command_positions(text: str) -> list[int]:
    """Indexes where a command can start outside quoted or escaped text: the start and after each ; | & ( {."""
    positions = [0]
    quote = ""
    index = 0
    while index < len(text):
        char = text[index]
        if quote:
            if char == quote:
                quote = ""
            elif quote == '"' and char in "\\`":
                index += 1  # An escaped quote (POSIX backslash or PowerShell backtick) stays inside the string.
        elif char in "\\`":
            index += 1
        elif char in "'\"":
            quote = char
        elif char in ";|&({":
            positions.append(index + 1)
        index += 1
    return positions


def _starts_in_powershell(command: str) -> bool:
    """Whether PowerShell-only syntax appears at command position, outside any quoted or escaped text."""
    if POWERSHELL_PROMPT.match(command) is not None:
        return True
    return any(POWERSHELL_COMMAND.match(command, position) is not None
               for position in _unquoted_command_positions(command))


def _shell_for(command: str, syntax: str | None) -> str:
    """The shell a command is written for: the file or fence decides, else its command-position syntax."""
    if syntax is not None:
        return syntax
    return "powershell" if _starts_in_powershell(command) else "posix"


def _fence_syntax(language: str) -> str | None:
    """The syntax a markdown fence's language tag names, if it names one."""
    language = language.lower()
    if language in POWERSHELL_FENCES:
        return "powershell"
    return "posix" if language in POSIX_FENCES else None


def _split_command_line(text: str) -> tuple[list[str], bool]:
    """Split a Windows command line (a Start-Process argument string) into arguments."""
    arguments: list[str] = []
    current: list[str] = []
    started = False
    quoted = False
    index = 0
    while index < len(text):
        char = text[index]
        if char == "\\":
            run = index
            while run < len(text) and text[run] == "\\":
                run += 1
            count = run - index
            started = True
            if text.startswith('"', run):
                current.append("\\" * (count // 2))  # Backslashes before a quote: half literal, an odd one escapes it.
                if count % 2:
                    current.append('"')
                    index = run + 1
                else:
                    index = run
                continue
            current.append("\\" * count)
            index = run
            continue
        if char == '"':
            quoted = not quoted
            started = True
        elif char.isspace() and not quoted:
            if started:
                arguments.append("".join(current))
                current, started = [], False
        else:
            current.append(char)
            started = True
        index += 1
    if started:
        arguments.append("".join(current))
    return arguments, not quoted


def _chain(words: list[Word], index: int) -> tuple[list[Word], int]:
    """The PowerShell argument at index (a comma-joined array is one argument) and the next index."""
    chain = [words[index]]
    index += 1
    while index < len(words) and words[index].joined:
        chain.append(words[index])
        index += 1
    return chain, index


def _resolve_parameter(name: str) -> str | None:
    """The Start-Process parameter a (possibly abbreviated) name selects, or None."""
    name = name.lower()
    if name == "args":
        return "argumentlist"
    matches = [candidate for candidate in START_PROCESS_VALUES + START_PROCESS_SWITCHES
               if name and candidate.startswith(name)]
    return matches[0] if len(matches) == 1 else None


def _start_process_argv(words: list[Word]) -> tuple[list[Word], bool]:
    """Rewrite Start-Process <file> -ArgumentList <args> as the child's command line.

    The argument list (one string, or an array whose elements are joined with
    spaces) is split like a Windows command line. Returns the words and whether
    the argument string parsed.
    """
    if not words or words[0].text.lower() not in START_PROCESS:
        return words, True
    positional: list[list[Word]] = []
    values: dict[str, list[Word]] = {}
    index = 1
    while index < len(words):
        word = words[index]
        if word.raw.startswith("-") and len(word.raw) > 1 and not word.joined:  # An unquoted -Name is a parameter.
            name, colon, attached = word.text[1:].partition(":")
            parameter = _resolve_parameter(name)
            chain: list[Word] = []
            if colon and attached:
                chain = [Word(attached, attached)]
                index += 1
                while index < len(words) and words[index].joined:
                    chain.append(words[index])
                    index += 1
            elif parameter in START_PROCESS_VALUES and index + 1 < len(words) and not words[index + 1].raw.startswith("-"):
                chain, index = _chain(words, index + 1)
            else:
                index += 1
            if parameter in START_PROCESS_VALUES and chain:
                values[parameter] = chain
            continue
        chain, index = _chain(words, index)
        positional.append(chain)
    file_chain = values.get("filepath") or (positional.pop(0) if positional else None)
    if not file_chain:
        return words, True
    argument_chain = values.get("argumentlist") or (positional.pop(0) if positional else [])
    arguments, balanced = _split_command_line(" ".join(word.text for word in argument_chain))
    return [file_chain[0]] + [Word(argument, argument) for argument in arguments], balanced


def _program(word: Word) -> str:
    """The lowercase program name of an argument, without its directory or .exe."""
    name = re.split(r"[\\/]", word.text.lower())[-1]
    return name[:-4] if name.endswith(".exe") else name


def _tail_payloads(tail: list[Word], shell: str, *, alone: bool = False) -> list[tuple[str, str]]:
    """Command strings a wrapper runs for its remaining arguments.

    ssh, eval and powershell -Command join the remaining arguments with spaces
    and run the result, so the joined string is the whole payload and a later
    argument (ssh host "./client" --hidden-window) reaches the client. cmd /c
    strips quotes from its command line by rules that depend on its content, so
    with alone=True every argument that is itself a command string (contains
    spaces or shell operators) is also validated alone: when in doubt, reject.
    """
    if not tail:
        return []
    if shell == "cmd" and len(tail) > 1:
        joined = " ".join(f'"{word.text}"' if re.search(r"\s", word.text) else word.text for word in tail)
    else:
        joined = " ".join(word.text for word in tail)
    payloads = [(joined, shell)]
    if alone:
        payloads.extend((word.text, shell) for word in tail
                        if COMPLEX_ARGUMENT.search(word.text) and word.text != joined)
    return payloads


def _env_split_payloads(rest: list[Word]) -> list[tuple[str, str]]:
    """The command string of env -S / --split-string, with the arguments that follow it appended.

    env splits the option value into words and runs them as a command, so the
    value is validated like any other command string.
    """
    values = WRAPPER_VALUE_OPTIONS["env"]
    index = 0
    while index < len(rest):
        text = rest[index].text
        if text == "--" or len(text) < 2 or not text.startswith("-"):
            break
        value: str | None = None
        consumed = 1
        if text.startswith("--"):
            name, equals, attached = text.partition("=")
            if name == "--split-string":
                value = attached if equals else (rest[index + 1].text if index + 1 < len(rest) else "")
                consumed = 1 if equals else 2
            elif text in values:
                consumed = 2
        else:
            for position, letter in enumerate(text[1:], 1):
                if letter == "S" or "-" + letter in values:
                    attached = text[position + 1:]
                    consumed = 1 if attached else 2
                    if letter == "S":
                        value = attached or (rest[index + 1].text if index + 1 < len(rest) else "")
                    break
        if value is not None:
            if not value:
                return []
            tail = [word.text for word in rest[index + consumed:]]
            return [(" ".join([value] + tail), "posix")]
        index += consumed
    return []


def _payloads(words: list[Word]) -> list[tuple[str, str]]:
    """(command string, shell) of every shell-wrapper payload among a command's arguments."""
    found: list[tuple[str, str]] = []
    for index, word in enumerate(words):
        program = _program(word)
        rest = words[index + 1:]
        if program in POSIX_SHELLS or program in COMMAND_STRING_FLAG_PROGRAMS:
            for offset, argument in enumerate(rest):
                if POSIX_COMMAND_FLAG.fullmatch(argument.text) or argument.text == "--command":
                    if offset + 1 < len(rest):
                        found.append((rest[offset + 1].text, "posix"))
                    break
        elif program in POWERSHELL_SHELLS:
            for offset, argument in enumerate(rest):
                if POWERSHELL_COMMAND_FLAG.fullmatch(argument.text):
                    found.extend(_tail_payloads(rest[offset + 1:], "powershell"))
                    break
        elif program == "cmd":
            for offset, argument in enumerate(rest):
                if argument.text.lower() in CMD_COMMAND_FLAGS:
                    found.extend(_tail_payloads(rest[offset + 1:], "cmd", alone=True))
                    break
        elif program == "ssh":
            offset = 0
            while offset < len(rest) and rest[offset].text.startswith("-"):
                option = rest[offset].text
                offset += 2 if len(option) == 2 and option[1] in SSH_VALUE_OPTIONS else 1
            found.extend(_tail_payloads(rest[offset + 1:], "posix"))
        elif program == "eval":
            found.extend(_tail_payloads(rest, "posix"))
        elif program == "env":
            found.extend(_env_split_payloads(rest))
        elif program in ("invoke-expression", "iex"):
            found.extend(_tail_payloads(rest, "powershell"))
    return found


def _has_flag(words: list[Word]) -> bool:
    return any(word.text == FLAG for word in words)


def _wrapped_command(words: list[Word], start: int) -> tuple[int | None, bool]:
    """The index of the command that the wrappers at start run, and whether that command only looks a name up.

    Wrapper options are parsed so that a switch without a value (sudo -E, env -i)
    does not hide the command after it, while an option that takes a value
    consumes it. The index is None when the wrapper is not one whose options are
    parsed here (ssh, su, eval), so callers keep their conservative reading.
    """
    index = start
    while index < len(words):
        program = _program(words[index])
        if program not in PREFIX_WRAPPERS or program in COMMAND_STRING_WRAPPERS:
            return index, False  # ssh and eval run a command string that _payloads validates.
        if program not in OPTION_PARSED_WRAPPERS:
            return None, False
        values = WRAPPER_VALUE_OPTIONS.get(program, set())
        positionals = WRAPPER_POSITIONALS.get(program, 0)
        index += 1
        while index < len(words):
            text = words[index].text
            if text == "--":
                index += 1
                break
            if text.startswith("-") and len(text) > 1:
                if text in LOOKUP_OPTIONS or text in WRAPPER_LOOKUP_OPTIONS.get(program, ()):
                    return index, True  # sudo --list, env --version and the like never run the command.
                consumed = 1
                if text.startswith("--"):
                    consumed = 2 if text in values else 1
                else:
                    for position, letter in enumerate(text[1:], 1):
                        if letter in LOOKUP_LETTERS.get(program, ""):
                            return index, True  # `command -pv name` and `sudo -l name` look up and never run it.
                        if "-" + letter in values:
                            consumed = 2 if position == len(text) - 1 else 1  # A value is attached or the next word.
                            break
                if consumed == 2 and program == "taskset":
                    positionals = 0
                index += consumed
            elif program in ("env", "sudo", "doas") and ASSIGNMENT_WORD.match(words[index].raw) is not None:
                index += 1
            elif positionals > 0:
                positionals -= 1
                index += 1
            else:
                break
    return None, False


def _is_binary_word(word: Word) -> bool:
    return any(BINARY_WORD.fullmatch(candidate) for candidate in (word.text, word.raw.strip("\"'")))


def _command_misses_flag(command: Command, variables: set[str], *, inline: bool, balanced: bool, depth: int) -> bool:
    """Whether one command (or a command string it wraps) launches the client without --hidden-window."""
    words = list(command.words)
    trusted = balanced
    if command.shell == "powershell":
        words, parsed = _start_process_argv(words)
        trusted = trusted and parsed
    start = 0
    while start < len(words) and (words[start].text in LEADING_KEYWORDS or (
            command.shell != "powershell" and ASSIGNMENT_WORD.match(words[start].raw) is not None)):
        start += 1
    if start >= len(words):
        return False
    wrapped = _program(words[start]) in PREFIX_WRAPPERS
    command_index, lookup = _wrapped_command(words, start) if wrapped else (start, False)
    if lookup or (command_index is not None and command_index < len(words)
                  and _program(words[command_index]) in TEXT_PROGRAMS):
        return False  # The arguments of echo, printf, cat and the like are text, never a command line to run.

    def lacks_flag(arguments: list[Word]) -> bool:
        return not (trusted and _has_flag(arguments))

    command_string = (command_index is not None and command_index < len(words)
                      and _program(words[command_index]) in COMMAND_STRING_WRAPPERS)
    for index in range(start, len(words)):
        if not _is_binary_word(words[index]):
            continue
        if command_string and index > command_index:
            continue  # The wrapper runs a command string; the payload check below decides whether it launches.
        if (index > start and index != command_index and words[index - 1].text.startswith("-")
                and not (depth > 0 and words[start].text.startswith("-"))):
            # Value of another option. A command after a wrapper's switches is not, and neither is anything
            # in a wrapper's command string that starts with an option (ssh host --flag ./client).
            continue
        argument = words[index + 1].text if index + 1 < len(words) else None
        at_command = index == start or wrapped
        bare = at_command and not inline and (
            argument is None or argument[:1] in ("*", "@", "$") or words[index + 1].grouped)
        option = argument is not None and OPTION_NEXT.match(argument) is not None
        if (bare or option) and lacks_flag(words[index + 1:]):
            return True
    target = command_index if command_index is not None and command_index < len(words) else start
    for name in variables:
        if re.fullmatch(r"[\"']?\$\{?" + re.escape(name) + r"\}?[\"']?", words[target].raw) is None:
            continue
        argument = words[target + 1].text if target + 1 < len(words) else ""
        if argument[:1] not in ("=", "+", ".", "[") and lacks_flag(words[target + 1:]):
            return True
    for payload, shell in _payloads(words[start:]):
        if BINARY_PATTERN.search(payload) is None and not any(name in payload for name in variables):
            continue  # A payload that names neither the binary nor a tracked client variable cannot launch it.
        if depth >= MAX_DEPTH:
            return True  # Nested too deeply to validate: fail closed.
        if _launches(payload, set(variables), inline=inline, syntax=shell, depth=depth + 1):
            return True
    return False


def _apply_assignments(command: str, variables: set[str]) -> None:
    """Track or forget the variables this command assigns."""
    for match in VARIABLE_ASSIGNMENT.finditer(command):
        name = match.group(1) or match.group(2)
        if BINARY_PATTERN.search(command, match.end()) is not None:
            variables.add(name)
        else:
            variables.discard(name)


def _launches(scope: str, variables: set[str], *, inline: bool = False, syntax: str | None = None,
              depth: int = 0) -> bool:
    """Whether the text scope launches the client without --hidden-window.

    Assignments update variables in command order, after the launch check of
    the command that contains them, including in exempt scopes.
    """
    exempt = EXEMPT in scope
    try:
        commands, balanced = _segment(_strip_prompt(scope), _shell_for(scope, syntax))
    except _NestingLimit:
        # Nested too deeply to validate: fail closed for any text that names the client or a tracked variable.
        return not exempt and (BINARY_PATTERN.search(scope) is not None or any(name in scope for name in variables))
    found = False
    saved: list[set[str]] = []
    for command in commands:
        # A substitution body runs in a subshell: its assignments end with it. Nested commands precede their parent.
        while len(saved) > command.depth:
            variables.clear()
            variables.update(saved.pop())
        while len(saved) < command.depth:
            saved.append(set(variables))
        if not exempt and not found:
            found = _command_misses_flag(command, variables, inline=inline, balanced=balanced, depth=depth)
        _apply_assignments(command.masked, variables)
    while saved:
        variables.clear()
        variables.update(saved.pop())
    return found


def _python_string_texts(text: str) -> list[tuple[int, str]] | None:
    """(first line, decoded text) of every string literal, or None if text is not valid Python.

    The decoded text keeps the shell quotes and arguments inside the string. An
    f-string is one text with {} where an expression is substituted, so its
    literal pieces stay one command.
    """
    try:
        tree = ast.parse(text)
    except (SyntaxError, ValueError):
        return None
    texts: list[tuple[int, str]] = []

    def visit(node: ast.AST) -> None:
        if isinstance(node, ast.Constant) and isinstance(node.value, str):
            texts.append((node.lineno, node.value))
        elif isinstance(node, ast.JoinedStr):
            texts.append((node.lineno, "".join(
                part.value if isinstance(part, ast.Constant) and isinstance(part.value, str) else "{}"
                for part in node.values)))
        else:
            for child in ast.iter_child_nodes(node):
                visit(child)

    visit(tree)
    return texts


def _scan_python(path: str, text: str, lines: list[str]) -> list[Finding]:
    """Client launches inside Python string literals and docstrings."""
    def exempt(number: int) -> bool:
        return (1 <= number <= len(lines) and EXEMPT in lines[number - 1]) or (
            2 <= number <= len(lines) + 1 and EXEMPT in lines[number - 2])

    texts = _python_string_texts(text)
    findings: list[Finding] = []
    if texts is None:
        # Not parseable: fall back to the quoted literals of each line.
        for number, line in enumerate(lines, 1):
            if BINARY_PATTERN.search(line) is None or exempt(number):
                continue
            literals = [match.group("body") for match in PY_STRING.finditer(line)
                        if BINARY_PATTERN.search(match.group("body")) is not None]
            if any(_launches(scope, set(), inline=True) for scope in literals or [line]):
                findings.append(Finding(path, number, line.strip()))
        return findings
    reported: set[int] = set()
    for start, body in texts:
        if BINARY_PATTERN.search(body) is None:
            continue
        for offset, logical in _joined_lines(body.splitlines()):
            number = start + offset - 1
            if number in reported or BINARY_PATTERN.search(logical) is None or exempt(number):
                continue
            if _launches(logical, set(), inline=True):
                reported.add(number)
                shown = lines[number - 1].strip() if number <= len(lines) else logical.strip()
                findings.append(Finding(path, number, shown))
    return sorted(findings, key=lambda finding: finding.line)


def scan_text(path: str, text: str) -> list[Finding]:
    """Return the client command lines in text that lack --hidden-window."""
    if BINARY not in text and not _client_variables(text):
        return []
    suffix = Path(path).suffix.lower()
    variables: set[str] = set()
    lines = text.splitlines()
    findings: list[Finding] = []

    def exempt(number: int) -> bool:
        return number >= 2 and EXEMPT in lines[number - 2]

    if suffix == ".py":
        return _scan_python(path, text, lines)

    fenced = False
    markdown = suffix == ".md"
    fence_open: dict[int, bool] = {}
    fence_syntaxes: dict[int, str | None] = {}
    fence_language = ""
    for number, line in enumerate(lines, 1):
        opening = FENCE.match(line) if markdown else None
        if opening:
            fenced = not fenced
            fence_language = opening.group(2) if fenced else ""
        fence_open[number] = fenced
        fence_syntaxes[number] = _fence_syntax(fence_language)
    file_syntax = {".ps1": "powershell", ".sh": "posix"}.get(suffix)
    for number, logical in _joined_lines(lines):
        syntax = fence_syntaxes[number] if markdown else file_syntax
        if markdown and not fence_open[number]:
            # Prose: spans are fragments, so the line's assignments apply first.
            variables.difference_update(match.group(1) or match.group(2)
                                        for match in VARIABLE_ASSIGNMENT.finditer(logical))
            variables.update(_client_variables(logical))
            if exempt(number):
                continue
            for span in INLINE_CODE.finditer(logical):
                if _launches(span.group(1), set(variables), inline=True):
                    findings.append(Finding(path, number, span.group(1).strip()))
            continue
        if markdown and FENCE.match(logical):
            continue
        if exempt(number):
            for command in _command_texts(logical, syntax):
                _apply_assignments(command, variables)
            continue
        if _launches(logical, variables, syntax=syntax):
            findings.append(Finding(path, number, logical.strip()))
    return findings


def scan_tree(root: Path) -> list[Finding]:
    """Scan the documentation and tool recipes under root."""
    root = Path(root)
    candidates: list[Path] = [path for path in sorted(root.glob("*.md")) if path.is_file()]
    for directory in SCAN_DIRECTORIES:
        for current, names, files in os.walk(root / directory):
            names[:] = sorted(name for name in names if name not in SKIP_DIRECTORIES)
            candidates.extend(Path(current) / name for name in sorted(files))
    findings: list[Finding] = []
    for path in candidates:
        relative = path.relative_to(root).as_posix()
        if (path.suffix.lower() not in SCAN_SUFFIXES or relative in SKIP_FILES
                or path.is_symlink() or not path.is_file() or path.stat().st_size > MAX_FILE_BYTES):
            continue
        findings.extend(scan_text(relative, path.read_text(encoding="utf-8", errors="replace")))
    return findings


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parents[2])
    args = parser.parse_args(argv)
    findings = scan_tree(args.root)
    for finding in findings:
        print(f"{finding.path}:{finding.line}: client command lacks {FLAG}: {finding.text[:160]}")
    if findings:
        print(f"{len(findings)} client command line(s) lack {FLAG}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
