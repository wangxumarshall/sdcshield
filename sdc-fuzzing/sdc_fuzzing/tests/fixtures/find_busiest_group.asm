ffff80008013ae08:	str	x0, [sp, #8]
ffff80008013ae0c:	sxtw	x3, w3
ffff80008013ae10:	ldr	x0, [sp]
ffff80008013ae14:	ldr	w2, [x21]
ffff80008013ae18:	bl	ffff8000807459d0 <_find_next_and_bit>
ffff80008013ae24:	mov	x25, x0
ffff80008013ae30:	b.ls	ffff80008013afe8 <find_busiest_group+0x2e0>
ffff80008013ae34:	ldp	x0, x1, [sp, #8]
ffff80008013ae38:	ldr	x2, [x28, #8]
ffff80008013ae3c:	ldr	x20, [x0, w25, sxtw #3]
ffff80008013ae40:	mov	w0, w25
ffff80008013ae44:	add	x27, x1, x20
ffff80008013ae48:	ldr	x23, [x27, #288]
ffff80008013ae4c:	add	x2, x2, x23
ffff80008013ae50:	str	x2, [x28, #8]
