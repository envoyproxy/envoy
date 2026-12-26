import unittest

from tools.code_format import check_format


class CheckFormatLuaRaisingApiTest(unittest.TestCase):

    def setUp(self):
        self.checker = check_format.FormatChecker(["check"])

    def _check_line(self, line, file_path="./source/extensions/filters/http/lua/lua_filter.cc"):
        errors = []
        self.checker.check_source_line(line, file_path, errors.append)
        return errors

    def test_bans_raising_lua_aux_apis(self):
        banned_calls = [
            "luaL_checkany(state, 1);",
            "luaL_checkint(state, 1);",
            "luaL_checkinteger(state, 1);",
            "luaL_checklong(state, 1);",
            "luaL_checknumber(state, 1);",
            "luaL_checkoption(state, 1, nullptr, opts);",
            "luaL_checkstack(state, 1, \"oom\");",
            "luaL_checkstring(state, 1);",
            "luaL_checklstring(state, 1, &len);",
            "luaL_checktype(state, 1, LUA_TTABLE);",
            "luaL_checkudata(state, 1, \"type\");",
            "luaL_optint(state, 1, 0);",
            "luaL_optinteger(state, 1, 0);",
            "luaL_optlong(state, 1, 0);",
            "luaL_optnumber(state, 1, 0);",
            "luaL_optstring(state, 1, \"\");",
            "luaL_optlstring(state, 1, \"\", &len);",
        ]
        for call in banned_calls:
            with self.subTest(call=call):
                errors = self._check_line(call)
                self.assertTrue(
                    any("Don't use luaL_check*()/luaL_opt*()" in e for e in errors),
                    f"Expected {call!r} to be rejected, got: {errors}",
                )

    def test_allows_raising_lua_aux_apis_in_allowlisted_header(self):
        allowlisted_path = "./source/extensions/filters/common/lua/lua.h"
        for call in [
                "luaL_checkudata(state, 1, typeid(T).name());",
                "luaL_checkoption(state, 1, nullptr, opts);",
                "luaL_checkstack(state, 1, \"oom\");",
        ]:
            with self.subTest(call=call):
                self.assertEqual(self._check_line(call, file_path=allowlisted_path), [])

    def test_allows_non_raising_lua_aux_apis(self):
        for call in [
                "luaL_newstate();",
                "luaL_openlibs(state);",
                "luaL_ref(state, LUA_REGISTRYINDEX);",
                "luaL_unref(state, LUA_REGISTRYINDEX, ref);",
                "luaL_getmetatable(state, \"type\");",
        ]:
            with self.subTest(call=call):
                self.assertEqual(self._check_line(call), [])


if __name__ == "__main__":
    unittest.main()
