#!/usr/bin/bash
# Native Linux layer M1 self-test: one PASS or FAIL line per check, then timing lines.
check() {
    local name=$1 expected=$2 actual
    actual=$(eval "$3" 2>&1)
    if [ "$actual" = "$expected" ]; then echo "PASS $name"; else echo "FAIL $name got [$actual]"; fi
}

check echo "hello" 'echo hello'
check arithmetic "42" 'echo $((6*7))'
check pipeline "1" 'ls / | grep -c usr'
check command_substitution "<hi>" 'x=$(echo hi); echo "<$x>"'
check subshell_exit "3" '(exit 3); echo $?'
check ls_root "yes" 'ls / | grep -q "^usr$" && echo yes'
check os_release "yes" 'grep -q Ubuntu /etc/os-release && echo yes'
check file_ops "b" 'rm -rf /tmp/st && mkdir /tmp/st && touch /tmp/st/a && mv /tmp/st/a /tmp/st/b && ls /tmp/st && rm -r /tmp/st'
check python_sum "499999500000" 'python3 -c "print(sum(range(10**6)))"'
check python_threads "160000" 'python3 -c "
import threading
n = 0
l = threading.Lock()
def w():
    global n
    for _ in range(20000):
        with l:
            n += 1
ts = [threading.Thread(target=w) for _ in range(8)]
[t.start() for t in ts]
[t.join() for t in ts]
print(n)"'
check trap "caught after" "bash -c 'trap \"printf caught\" USR1; kill -USR1 \$\$; echo \" after\"'"
check background_wait "done" 'sleep 1 & wait; echo done'
check segfault_status "139" '/opt/pinguin/segv; echo $?'
check sigpipe "y" 'yes | head -n 1'

start=$(date +%s%N)
python3 -c 'sum(range(10**7))'
end=$(date +%s%N)
echo "TIME python_loop $(( (end - start) / 1000000 ))"
