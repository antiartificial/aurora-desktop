module github.com/antiartificial/aurora/adapter/linux

go 1.27.1

replace github.com/antiartificial/aurora/bus => ../../bus

require github.com/antiartificial/aurora/bus v0.0.0

require (
	github.com/antiartificial/aurora/contracts/object v0.0.0 // indirect
	golang.org/x/sys v0.49.0 // indirect
)

replace github.com/antiartificial/aurora/contracts/object => ../../contracts/object
