typedef unsigned int u32;
typedef unsigned char u8;
static u32 be(u32 v) { return __builtin_bswap32(v); }
static int starts(const char *a, const char *b) { while (*b) if (*a++ != *b++) return 0; return 1; }
/* reg of the depth-1 node named memory or memory@..., length in *len */
static u32 *memreg(u8 *f, u32 *len)
{
	if (be(*(u32 *)f) != 0xd00dfeed) return 0;
	u32 *p = (u32 *)(f + be(((u32 *)f)[2])), *end = (u32 *)((u8 *)p + be(((u32 *)f)[9]));
	char *str = (char *)f + be(((u32 *)f)[3]);
	int depth = 0, in = 0;
	while (p < end) {
		u32 t = be(*p++);
		if (t == 1) {
			char *n = (char *)p;
			u32 l = 0;
			while (n[l]) l++;
			depth++;
			in = depth == 2 && starts(n, "memory") && (!n[6] || n[6] == '@');
			p += l / 4 + 1;
		} else if (t == 2) {
			if (in && depth == 2) in = 0;
			depth--;
		} else if (t == 3) {
			u32 l = be(p[0]); char *n = str + be(p[1]);
			if (in && depth == 2 && starts(n, "reg") && !n[3]) { *len = l; return p + 2; }
			p += 2 + (l + 3) / 4;
		} else if (t == 9) break;
	}
	return 0;
}
void fixmem(u8 *theirs, u8 *ours)
{
	u32 a = 0, b = 0, *s = memreg(theirs, &a), *d = memreg(ours, &b), i;
	if (!s || !d || a > b) return;	/* keep the built-in fallback */
	for (i = 0; i < b / 4; i++) d[i] = i < a / 4 ? s[i] : 0;
}
