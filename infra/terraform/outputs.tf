output "proxy_url" { value = "http://${aws_instance.proxy.public_ip}:8080/" }
output "proxy_instance_id" { value = aws_instance.proxy.id }
output "backend_instance_ids" { value = aws_instance.backend[*].id }
output "release_bucket" { value = aws_s3_bucket.releases.id }
output "ssm_document" { value = aws_ssm_document.deploy.name }
output "github_deploy_role_arn" { value = try(aws_iam_role.github[0].arn, null) }
output "application_log_group" { value = aws_cloudwatch_log_group.app.name }
output "deployment_log_group" { value = aws_cloudwatch_log_group.deploy.name }
