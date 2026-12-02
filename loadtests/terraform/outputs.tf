output "db_vm_name" {
  value = libvirt_domain.db_vm.name
}

output "loadgen_vm_name" {
  value = libvirt_domain.loadgen_vm.name
}

output "db_mac" {
  value = var.db_mac
}

output "loadgen_mac" {
  value = var.loadgen_mac
}
