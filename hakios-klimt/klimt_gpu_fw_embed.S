.section .rodata.gpu_fw, "a"
.balign 16
.global _gpu_fw_start
_gpu_fw_start:
.incbin "/home/sad/Desktop/hakios/hakios-klimt/dumps/gpu/mali_csffw.bin"
.global _gpu_fw_end
_gpu_fw_end:
