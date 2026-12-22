/* lua_farfa.h -- force-included before every Lua source file (-include).
 * print() goes to the program's console (see src/desktop/lua/lua_host.c). */
#ifndef FARFA_LUA_PRELUDE_H
#define FARFA_LUA_PRELUDE_H
void flua_write(const char *s, unsigned long n);
#define lua_writestring(s, l)        flua_write((s), (l))
#define lua_writeline()              flua_write("\n", 1)
#define lua_writestringerror(s, p)   flua_write((s), 0)
#define lua_getlocaledecpoint()      '.'
#endif
