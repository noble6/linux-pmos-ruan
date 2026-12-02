/*
 * Runs in place of Image. Copies the RAM map from the bootloader's device
 * tree (x0) into ours and starts the real Image, 2 MiB above, with ours.
 */
	.globl _start
_start:
.Lbase:	b	go
	.long	0
	.quad	0			/* text_offset */
	.quad	IMAGE_SIZE		/* image_size */
	.quad	0xa			/* flags: 4K, anywhere */
	.quad	0, 0, 0
	.ascii	"ARM\x64"
	.long	0
go:
	adr	x19, .Lbase
	ldr	x5, =DTB_OFF
	add	x20, x19, x5
	ldr	x5, =KERNEL_OFF
	add	x21, x19, x5
	add	x6, x19, #0x10000	/* stack: below the dtb */
	mov	sp, x6
	mov	x1, x20
	bl	fixmem
	ldr	w1, [x20, #4]		/* drop stale lines over our dtb */
	rev	w1, w1
	add	x1, x20, x1
	mov	x2, x20
1:	dc	civac, x2
	add	x2, x2, #64
	cmp	x2, x1
	b.lo	1b
	dsb	sy
#ifdef NOWDT
	ldr	x2, =0x17410000	/* stop the watchdog the bootloader left running */
	str	wzr, [x2, #8]
	dsb	sy
#endif
	mov	x0, x20
	mov	x1, xzr
	mov	x2, xzr
	mov	x3, xzr
	br	x21
	.ltorg
