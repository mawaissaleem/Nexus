#include "nexus/core/query.hpp"
#include "nexus/providers/dangerous_command.hpp"
#include "nexus/providers/shell_provider.hpp"
#include <atomic>
#include <cassert>
#include <iostream>

using nexus::providers::is_dangerous_command;
using nexus::providers::is_dangerous_argv;

int main() {
    const char* dangerous[] = {
        "rm -rf /",
        "rm -fr ~/x",
        "rm -r dir",
        "rm -f file",
        "rm -Rf dir",
        "rm file --recursive",
        "rm --force file",
        "rm -i -rf x",
        "/bin/rm -rf x",
        "dd if=/dev/zero of=/dev/sda",
        "mkfs /dev/sda1",
        "mkfs.ext4 /dev/sda1",
        "shred secret",
        "wipefs -a /dev/sda",
        "fdisk /dev/sda",
        "parted /dev/sda",
        "sfdisk /dev/sda",
        "shutdown now",
        "reboot",
        "poweroff",
        "halt",
        "systemctl poweroff",
        "systemctl reboot",
        "systemctl halt",
        "chmod -R 777 /",
        "chown -R me /",
        "echo hi > /dev/sda",
        "echo hi >/dev/nvme0n1",
        ":(){ :|:& };:",
        "sudo rm -rf /",
        "sudo -E rm -rf /",
        "FOO=1 rm -rf x",
        "ls; rm -rf x",
        "ls && rm -rf x",
        "ls || shutdown now",
        "ls | dd of=/dev/sda",
        "ls & reboot",
        "ls\nreboot",
        "(rm -rf x)",
        "echo $(rm -rf x)",
        "nohup shutdown now",
        "xargs rm -rf",
        "echo 'a b' ; 'rm' -rf x",
        "sh -c \"rm -rf /\"",
        "bash -c 'rm -rf /'",
        "bash -lc 'ls; reboot'",
        "sudo sh -c 'mkfs.ext4 /dev/sda1'",
        "sudo -u bob rm -rf /",
        "sudo -u root shutdown now",
        "doas -u bob reboot",
        "env -u FOO rm -rf x",
        "for f in *; do rm -rf \"$f\"; done",
        "if true; then reboot; fi",
        "{ rm -rf /; }",
        "! rm -rf x",
        "sudo -iu bob rm -rf /",
        "sudo --user bob rm -rf /",
        "sudo --group wheel reboot",
        "sudo --user=bob rm -rf /",
        "env --unset FOO rm -rf /",
        "exec -a name dd if=/dev/zero of=/dev/sda",
        "sudo -u bob rm -rf /",
        "command dd if=/dev/zero of=/dev/sda",
        "sudo -uroot rm -rf /",
        "sudo -uhttp rm -rf /",
        "sudo --user=root rm -rf /",
        "sudo --chdir=/tmp rm -rf /",
        "env -uFOOC rm -rf /",
        // Value options of time and xargs: the value is not the command.
        "time -o out.txt rm -rf /",
        "time --output out.txt rm -rf /",
        "time -f %e rm -rf /",
        "time --format %e reboot",
        "xargs -n 1 rm -rf",
        "xargs -I {} rm -rf {}",
        "xargs -L 1 rm -rf",
        "xargs -P 4 rm -rf",
        "xargs -s 100 rm -rf",
        "xargs -a list.txt rm -rf",
        "xargs -d , rm -rf",
        "xargs -E END rm -rf",
        "xargs -0n 1 rm -rf",
        "xargs --max-args 1 rm -rf",
        // env -S runs its value as a command line, followed by the remaining arguments.
        "env -S 'rm -rf /'",
        "env -S'rm -rf /'",
        "env -iS 'rm -rf /'",
        "env --split-string 'rm -rf /'",
        "env --split-string='rm -rf /'",
        "env -S 'rm' -rf /",
        "env -S 'FOO=1 reboot'",
        "env -S \"sh -c 'rm -rf /'\"",
        "sudo env -S 'sudo -u bob rm -rf /'",
        // Abbreviated long options, which getopt accepts as long as they are unique.
        "sudo --us bob rm -rf /",
        "sudo --use bob rm -rf /",
        "sudo --us=bob rm -rf /",
        "env --un FOO rm -rf /",
        "env --spl 'rm -rf /'",
        "time --out f rm -rf /",
        "xargs --max-a 1 rm -rf",
        // An option value that ends in a wrapper's name must not change how the rest is read.
        "sudo --prompt=/xargs -E rm -rf /",
        "sudo -p/xargs -E rm -rf /",
        "sudo -p /xargs -E rm -rf /",
        "time X=/xargs -E rm -rf /",
        // xargs -e, -i and -l take only the rest of their own cluster, never the next word.
        "xargs -ifiles rm -rf files",
        "xargs -eofs rm -rf /",
        "xargs -lP rm -rf",
        "xargs -in reboot",
        "xargs -eP rm -rf /",
        "xargs -ia dd if=/dev/zero",
        // sudo's short value options: chroot, auth type, login class.
        "sudo -R /mnt rm -rf /",
        "sudo -a xargs -E rm -rf /",
        "sudo -c staff rm -rf /",
        // Their long forms, and an exact no-value name that is a prefix of a value option.
        "sudo --auth-type xargs -E rm -rf /",
        "sudo --au xargs -E rm -rf /",
        "sudo --login-class xargs -E rm -rf /",
        "sudo --login rm -rf /",
        "xargs --eof rm -rf /",
        "doas -a style rm -rf /",
        // A wrapper named by its full path is still that wrapper.
        "/usr/bin/sudo rm -rf /",
        "/usr/bin/env -S 'rm -rf /'",
        "/usr/bin/xargs rm -rf",
        "/usr/bin/time -o f rm -rf /",
    };
    for (const char* cmd : dangerous) {
        assert(is_dangerous_command(cmd));
    }

    const char* harmless[] = {
        "",
        "ls -la",
        "rm file",
        "rm -i file",
        "rmdir dir",
        "echo rm -rf /",
        "echo \"rm -rf /\"",
        "grep dd file",
        "git add .",
        "ls | grep reboot",
        "systemctl status ssh",
        "systemctl restart ssh",
        "chmod -R 755 dir",
        "chmod 755 /",
        "echo hi > out.txt",
        "echo hi > /dev/null",
        "cat /dev/sda1",
        "echo shutdown",
        "man mkfs",
        "ls; echo done",
        "sudo apt update",
        "sudo",
        "FOO=1",
        "ddrescue a b",
        "sh -c \"echo hi\"",
        "bash script.sh",
        "sudo -u bob ls",
        "sudo -iu bob ls",
        "sudo --user bob ls",
        "sudo --user=bob ls",
        "env --unset FOO ls",
        "exec -a name ls",
        "command -v dd",
        "command -V dd",
        "for f in *; do echo \"$f\"; done",
        "time -o out.txt ls",
        "time --output out.txt ls",
        "time -f %e ls",
        "xargs -n 1 echo",
        "xargs -I {} echo {}",
        "env -S 'echo hi'",
        "env -S'ls -la'",
        "env --split-string='ls -la'",
        "env -S 'echo rm -rf /'",
        "env -S",
        "env -S 'ls; echo' rm",
        "sudo --us bob ls",
        "env --un FOO ls",
        "sudo -- ls",
        "/usr/bin/sudo ls",
        "/usr/bin/env -S 'ls -la'",
    };
    for (const char* cmd : harmless) {
        assert(!is_dangerous_command(cmd));
    }

    // Argv launched without a shell: operator characters are plain word text, not separators.
    using Argv = std::vector<std::string>;
    assert(is_dangerous_argv(Argv{"sudo", "-iu", "bob", "rm", "-rf", "/"}));
    assert(is_dangerous_argv(Argv{"dd", "if=/dev/zero"}));
    assert(!is_dangerous_argv(Argv{"echo", "a;rm", "-rf", "/"}));
    assert(!is_dangerous_argv(Argv{"ls", ">", "/dev/sda"}));
    assert(!is_dangerous_argv(Argv{}));
    assert(is_dangerous_argv(Argv{"env", "-S", "rm -rf /"}));
    assert(is_dangerous_argv(Argv{"xargs", "-n", "1", "rm", "-rf"}));
    assert(!is_dangerous_argv(Argv{"env", "-S", "ls -la"}));

    // env -S nested past the depth limit asks instead of expanding further, however harmless the end is.
    {
        Argv nested;
        for (int level = 0; level < 10; ++level) nested.insert(nested.end(), {"env", "-S", "env"});
        nested.emplace_back("ls");
        assert(is_dangerous_argv(nested));
        Argv shallow = {"env", "-S", "env", "-S", "env", "ls"};
        assert(!is_dangerous_argv(shallow));
    }

    // The shell provider asks before a dangerous command and stays plain for a normal one.
    nexus::providers::ShellProvider provider;
    const std::atomic<bool> cancel{false};
    auto risky = provider.search(nexus::core::Query(">rm -rf /tmp/x", ">"), cancel);
    assert(risky.size() == 1 && risky[0].confirm);
    assert(risky[0].execution_payload == "rm -rf /tmp/x");
    auto plain = provider.search(nexus::core::Query(">ls -la", ">"), cancel);
    assert(plain.size() == 1 && !plain[0].confirm);

    std::cout << "All dangerous command tests passed successfully!\n";
    return 0;
}
