"""Registration overrides must fail before CTest executes the selected shard."""

from unittest import TestCase, main

from ci_results import check_paths


class RegistrationTest(TestCase):
    def test_overrides(self) -> None:
        paths = [
            "HOME=/private/home",
            "GST_REGISTRY=/private/reg",
            "TMPDIR=/private/tmp",
        ]
        env = {"name": "ENVIRONMENT", "value": paths}
        case = {"name": "probe", "command": ["printenv", "HOME"], "properties": [env]}
        check_paths([case])
        for key in (
            "HOME",
            "GST_REGISTRY",
            "TMPDIR",
            "XDG_RUNTIME_DIR",
            "GST_REGISTRY_1_0",
        ):
            for operation in ("set:/shared", "unset:", "reset:"):
                change = {
                    "name": "ENVIRONMENT_MODIFICATION",
                    "value": [f"{key}={operation}"],
                }
                with (
                    self.subTest(key=key, operation=operation),
                    self.assertRaisesRegex(SystemExit, key),
                ):
                    check_paths([{**case, "properties": [env, change]}])
        for key in ("XDG_RUNTIME_DIR", "GST_REGISTRY_1_0"):
            override = {"name": "ENVIRONMENT", "value": [*paths, key + "=/shared"]}
            with self.subTest(key=key), self.assertRaisesRegex(SystemExit, key):
                check_paths([{**case, "properties": [override]}])
        for command in (
            ["cmake", "-E", "env", "GST_REGISTRY=/shared", "probe"],
            ["/usr/bin/env", "XDG_RUNTIME_DIR=/shared", "probe"],
            ["env", "-u", "TMPDIR", "probe"],
            ["env", "-i", "probe"],
            ["sh", "-c", "unset HOME; exec probe"],
            ["sh", "-c", "TMPDIR=/shared exec probe"],
        ):
            with (
                self.subTest(command=command),
                self.assertRaisesRegex(SystemExit, "command"),
            ):
                check_paths([{**case, "command": command}])


if __name__ == "__main__":
    main()
