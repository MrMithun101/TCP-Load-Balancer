data "aws_caller_identity" "current" {}
data "aws_availability_zones" "available" { state = "available" }
data "aws_ssm_parameter" "ami" {
  name = "/aws/service/ami-amazon-linux-latest/al2023-ami-kernel-default-x86_64"
}
locals {
  release_sha = filesha256(var.release_file)
  source_key  = "releases/${local.release_sha}.tgz"
}
resource "aws_vpc" "demo" {
  cidr_block           = "10.42.0.0/16"
  enable_dns_support   = true
  enable_dns_hostnames = true
}
resource "aws_subnet" "demo" {
  vpc_id                  = aws_vpc.demo.id
  cidr_block              = "10.42.1.0/24"
  availability_zone       = data.aws_availability_zones.available.names[0]
  map_public_ip_on_launch = true
}
resource "aws_internet_gateway" "demo" { vpc_id = aws_vpc.demo.id }
resource "aws_route_table" "demo" {
  vpc_id = aws_vpc.demo.id
  route {
    cidr_block = "0.0.0.0/0"
    gateway_id = aws_internet_gateway.demo.id
  }
}
resource "aws_route_table_association" "demo" {
  subnet_id      = aws_subnet.demo.id
  route_table_id = aws_route_table.demo.id
}
resource "aws_security_group" "proxy" {
  name_prefix = "${var.project}-proxy-"
  vpc_id      = aws_vpc.demo.id
  ingress {
    from_port   = 8080
    to_port     = 8080
    protocol    = "tcp"
    cidr_blocks = [var.client_cidr]
  }
  egress {
    from_port   = 0
    to_port     = 0
    protocol    = "-1"
    cidr_blocks = ["0.0.0.0/0"]
  }
}
resource "aws_security_group" "backend" {
  name_prefix = "${var.project}-backend-"
  vpc_id      = aws_vpc.demo.id
  ingress {
    from_port       = 8081
    to_port         = 8081
    protocol        = "tcp"
    security_groups = [aws_security_group.proxy.id]
  }
  egress {
    from_port   = 0
    to_port     = 0
    protocol    = "-1"
    cidr_blocks = ["0.0.0.0/0"]
  }
}
resource "aws_s3_bucket" "releases" {
  bucket        = "${var.project}-${data.aws_caller_identity.current.account_id}-${var.region}"
  force_destroy = true # Dedicated demo bucket; terraform destroy removes its release history.
}
resource "aws_s3_bucket_public_access_block" "releases" {
  bucket                  = aws_s3_bucket.releases.id
  block_public_acls       = true
  block_public_policy     = true
  ignore_public_acls      = true
  restrict_public_buckets = true
}
resource "aws_s3_bucket_versioning" "releases" {
  bucket = aws_s3_bucket.releases.id
  versioning_configuration { status = "Enabled" }
}
resource "aws_s3_bucket_server_side_encryption_configuration" "releases" {
  bucket = aws_s3_bucket.releases.id
  rule {
    apply_server_side_encryption_by_default { sse_algorithm = "AES256" }
  }
}
resource "aws_s3_bucket_policy" "releases" {
  bucket = aws_s3_bucket.releases.id
  policy = jsonencode({
    Version = "2012-10-17"
    Statement = [{
      Effect    = "Deny", Principal = "*", Action = "s3:*"
      Resource  = [aws_s3_bucket.releases.arn, "${aws_s3_bucket.releases.arn}/*"]
      Condition = { Bool = { "aws:SecureTransport" = "false" } }
    }]
  })
}
resource "aws_s3_object" "initial" {
  bucket      = aws_s3_bucket.releases.id
  key         = local.source_key
  source      = var.release_file
  source_hash = local.release_sha
  depends_on  = [aws_s3_bucket_versioning.releases]
}
resource "aws_cloudwatch_log_group" "app" {
  name              = "/${var.project}/application"
  retention_in_days = 7
}
resource "aws_cloudwatch_log_group" "deploy" {
  name              = "/${var.project}/deploy"
  retention_in_days = 7
}
resource "aws_iam_role" "instance" {
  name_prefix = "${var.project}-instance-"
  assume_role_policy = jsonencode({
    Version   = "2012-10-17"
    Statement = [{ Effect = "Allow", Principal = { Service = "ec2.amazonaws.com" }, Action = "sts:AssumeRole" }]
  })
}
resource "aws_iam_role_policy_attachment" "ssm" {
  role       = aws_iam_role.instance.name
  policy_arn = "arn:aws:iam::aws:policy/AmazonSSMManagedInstanceCore"
}
resource "aws_iam_role_policy" "instance" {
  role = aws_iam_role.instance.id
  policy = jsonencode({
    Version = "2012-10-17"
    Statement = [
      { Effect = "Allow", Action = ["s3:GetObject"], Resource = "${aws_s3_bucket.releases.arn}/releases/*" },
      { Effect = "Allow", Action = ["logs:DescribeLogGroups"], Resource = "*" },
      { Effect = "Allow", Action = ["logs:CreateLogStream", "logs:PutLogEvents", "logs:DescribeLogStreams"],
      Resource = ["${aws_cloudwatch_log_group.app.arn}:*", "${aws_cloudwatch_log_group.deploy.arn}:*"] }
    ]
  })
}
resource "aws_iam_instance_profile" "demo" { role = aws_iam_role.instance.name }
resource "aws_instance" "backend" {
  count                       = 2
  ami                         = data.aws_ssm_parameter.ami.value
  instance_type               = var.instance_type
  subnet_id                   = aws_subnet.demo.id
  vpc_security_group_ids      = [aws_security_group.backend.id]
  iam_instance_profile        = aws_iam_instance_profile.demo.name
  user_data_replace_on_change = true
  metadata_options {
    http_tokens                 = "required"
    http_put_response_hop_limit = 2 # Docker awslogs driver uses the instance role.
  }
  root_block_device {
    volume_size = 16
    encrypted   = true
    volume_type = "gp3"
  }
  user_data = templatefile("${path.module}/bootstrap.sh.tftpl", {
    role          = "backend", backend_id = "backend-${count.index + 1}", backends = "",
    region        = var.region, bucket = aws_s3_bucket.releases.id, key = aws_s3_object.initial.key,
    sha           = local.release_sha, log_group = aws_cloudwatch_log_group.app.name,
    deploy_script = file("${path.module}/../../deploy/remote-deploy.sh")
  })
  tags       = { Name = "${var.project}-backend-${count.index + 1}", Role = "backend" }
  depends_on = [aws_route_table_association.demo, aws_iam_role_policy.instance, aws_iam_role_policy_attachment.ssm]
}
resource "aws_instance" "proxy" {
  ami                         = data.aws_ssm_parameter.ami.value
  instance_type               = var.instance_type
  subnet_id                   = aws_subnet.demo.id
  vpc_security_group_ids      = [aws_security_group.proxy.id]
  iam_instance_profile        = aws_iam_instance_profile.demo.name
  user_data_replace_on_change = true
  metadata_options {
    http_tokens                 = "required"
    http_put_response_hop_limit = 2
  }
  root_block_device {
    volume_size = 16
    encrypted   = true
    volume_type = "gp3"
  }
  user_data = templatefile("${path.module}/bootstrap.sh.tftpl", {
    role          = "proxy", backend_id = "proxy",
    backends      = join(",", [for instance in aws_instance.backend : "${instance.private_ip}:8081"]),
    region        = var.region, bucket = aws_s3_bucket.releases.id, key = aws_s3_object.initial.key,
    sha           = local.release_sha, log_group = aws_cloudwatch_log_group.app.name,
    deploy_script = file("${path.module}/../../deploy/remote-deploy.sh")
  })
  tags       = { Name = "${var.project}-proxy", Role = "proxy" }
  depends_on = [aws_route_table_association.demo, aws_iam_role_policy.instance, aws_iam_role_policy_attachment.ssm]
}
