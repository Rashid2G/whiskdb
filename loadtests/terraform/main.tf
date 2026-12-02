terraform {
  required_version = ">= 1.5.0"
  required_providers {
    libvirt = {
      source  = "dmacvicar/libvirt"
      version = "~> 0.8.1"
    }
  }
}

provider "libvirt" {
  uri = var.libvirt_uri
}

# Copy-on-write OS disk for the Database Under Test VM
resource "libvirt_volume" "db_disk" {
  name             = "whiskdb-bench-${var.db_engine}-db.qcow2"
  pool             = var.storage_pool
  base_volume_name = var.base_image_name
  base_volume_pool = var.base_image_pool
  format           = "qcow2"
  size             = var.db_disk_size_bytes
}

# Copy-on-write OS disk for the k6 Load Generator VM
resource "libvirt_volume" "loadgen_disk" {
  name             = "whiskdb-bench-${var.db_engine}-loadgen.qcow2"
  pool             = var.storage_pool
  base_volume_name = var.base_image_name
  base_volume_pool = var.base_image_pool
  format           = "qcow2"
  size             = var.loadgen_disk_size_bytes
}

resource "libvirt_cloudinit_disk" "db_init" {
  name = "whiskdb-bench-${var.db_engine}-db-init.iso"
  pool = var.storage_pool
  user_data = templatefile("${path.module}/cloud-init/user-data.yaml.tftpl", {
    hostname   = "bench-db-${var.db_engine}"
    ssh_pubkey = trimspace(file(var.ssh_pubkey_path))
  })
}

resource "libvirt_cloudinit_disk" "loadgen_init" {
  name = "whiskdb-bench-${var.db_engine}-loadgen-init.iso"
  pool = var.storage_pool
  user_data = templatefile("${path.module}/cloud-init/user-data.yaml.tftpl", {
    hostname   = "bench-loadgen"
    ssh_pubkey = trimspace(file(var.ssh_pubkey_path))
  })
}

resource "libvirt_domain" "db_vm" {
  name      = "whiskdb-bench-db-${var.db_engine}"
  memory    = var.db_memory_mb
  vcpu      = var.db_vcpus
  autostart = false

  cpu {
    mode = "host-passthrough"
  }

  cloudinit = libvirt_cloudinit_disk.db_init.id

  network_interface {
    bridge = var.bridge_name
    mac    = var.db_mac
  }

  disk {
    volume_id = libvirt_volume.db_disk.id
  }

  console {
    type        = "pty"
    target_port = "0"
    target_type = "serial"
  }

  graphics {
    type        = "vnc"
    listen_type = "address"
    autoport    = true
  }
}

resource "libvirt_domain" "loadgen_vm" {
  name      = "whiskdb-bench-loadgen-${var.db_engine}"
  memory    = var.loadgen_memory_mb
  vcpu      = var.loadgen_vcpus
  autostart = false

  cpu {
    mode = "host-passthrough"
  }

  cloudinit = libvirt_cloudinit_disk.loadgen_init.id

  network_interface {
    bridge = var.bridge_name
    mac    = var.loadgen_mac
  }

  disk {
    volume_id = libvirt_volume.loadgen_disk.id
  }

  console {
    type        = "pty"
    target_port = "0"
    target_type = "serial"
  }

  graphics {
    type        = "vnc"
    listen_type = "address"
    autoport    = true
  }
}
