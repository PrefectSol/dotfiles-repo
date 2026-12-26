_distro_d=${XDG_DATA_HOME:-$HOME/.local/share}/distro
case ":$PATH:" in
*":$_distro_d/gcc/bin:"*) ;;
*) PATH=$HOME/.local/bin:$_distro_d/gcc/bin:$_distro_d/cuda/bin:$PATH ;;
esac
if [ -L "$_distro_d/cuda" ]; then
	export CUDA_HOME=$_distro_d/cuda CUDA_PATH=$_distro_d/cuda
	case ":${LD_LIBRARY_PATH:-}:" in
	*":$_distro_d/cuda/lib64:"*) ;;
	*) export LD_LIBRARY_PATH=$_distro_d/cuda/lib64${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH} ;;
	esac
fi
if [ -e /proc/driver/nvidia/version ]; then
	export LIBVA_DRIVER_NAME=nvidia NVD_BACKEND=direct MOZ_DISABLE_RDD_SANDBOX=1 WEBKIT_DMABUF_RENDERER_FORCE_SHM=1
fi
[ -z "${SSH_AUTH_SOCK:-}" ] && [ -n "${XDG_RUNTIME_DIR:-}" ] && export SSH_AUTH_SOCK=$XDG_RUNTIME_DIR/ssh-agent.socket
export EDITOR=nvim VISUAL=nvim PATH
unset _distro_d
