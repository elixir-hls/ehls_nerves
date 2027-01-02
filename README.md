# ehls_nerves

[Elixir HLS](https://github.com/elixir-hls/elixir-hls)'s runtime for Nerves: an application on a Linux SoC with an FPGA
loads the circuits written in Elixir and uses them from the BEAM. A board's package builds the circuits for it
([ehls_kr260](https://github.com/elixir-hls/ehls_kr260): the AMD KR260); an application depends on that one.

## Use

The board's package chooses this runtime; the application starts the FPGA:

```elixir
# the application's supervisor: the FPGA first, what uses it after it
children = [{EHLS.Nerves.FPGA, otp_app: :my_app}, MyApp.Worker]
Supervisor.start_link(children, strategy: :rest_for_one)
```

`EHLS.Nerves.FPGA` takes the build's files from the application's `priv/ehls`, has Linux load the bitstream with a device
tree overlay, and checks that the FPGA holds the design of that build. From then on instances, `EHLS.GPIO` and the block
packages' functions work as on any runtime of Elixir HLS, from any process. Before that, and after it has stopped, they
raise `:fpga_not_loaded`.

The system needs `/sys/kernel/config/device-tree/overlays`, `uio_pdrv_genirq` and a writable `/lib/firmware`; for the DMA
huge pages of 2 MiB (`HUGETLBFS`), made on demand, `io_uring` (`IO_URING`), which keeps
them in place, and `/proc/self/pagemap` as root.

## What works

| | |
|---|---|
| instances: `:start`, `:stop`, state read by name, memories of a state | yes |
| instances of levels, `EHLS.GPIO`, block packages' registers and memories | yes |
| one element at a time to an instance's input | yes |
| binaries to and from an instance (DMA), up to 1 MiB each | yes |
| memories the circuits read and write (`EHLS.Memory`), up to 1 GiB each | yes |
| memory that is there already, a display's, say, by its physical address, for the circuits to write or read (`EHLS.Nerves.Memory`) | yes |
| events (`EHLS.PubSub`), to any number of processes | yes |
| USB devices' control transfers (`EHLS.Nerves.USB`); their bulk endpoints into circuits by the board's package | yes |
| `use EHLS, on: :nif` | not yet |

On Nerves, `end_send` can DMA directly from a word-aligned refc binary when Linux can pin its pages and `/proc/self/pagemap`
confirms that they are physically contiguous. Other inputs use the existing hugepage copy path; outputs are still copied back
from the DMA page. This avoids the BEAM-to-FPGA copy for eligible inputs, but does not remove the copy made when a socket
receives data into a BEAM binary.

## Tests

`mix test` runs on the host: the NIF against a model of the SoC's registers (`c_src/model.h`), several processes at once.
`ELIXIR_HLS=<directory>` takes elixir-hls from a working copy.
